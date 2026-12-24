// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_discovery_sequence.h"

#include "ui_update_queue.h"

#include "accel_sensor_manager.h"
#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "batch_feed_reconcile.h"
#include "board_identity.h"
#include "chamber_air_modes.h"
#include "chamber_heater_backend.h"
#include "config.h"
#include "enclosure_top.h"
#include "firmware_fault_codes.h"
#include "helix_version.h"
#include "host_identity.h"
#include "http_executor.h"
#include "humidity_sensor_types.h"
#include "hv/hssl.h"
#include "hv/requests.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "layer_pause.h"
#include "led/led_controller.h"
#include "macro_executor.h"
#include "macro_fan_analyzer.h"
#include "macro_param_cache.h"
#include "macro_patterns.h"
#include "moonraker_api.h"
#include "moonraker_auth.h"
#include "moonraker_client.h"
#include "moonraker_subscription_merge.h"
#include "pause_descriptor.h"
#include "platform_info.h"
#include "plr_backend.h"
#include "power_device_parse.h"
#include "power_device_state.h"
#include "pre_print_preferences.h"
#include "print_start_params.h"
#include "print_start_profile.h"
#include "printer_detector.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "screws_tilt_dialect.h"
#include "sensor_manager.h"
#include "sensor_state.h"
#include "system/platform_tls.h"
#include "text_io.h"
#include "tool_offsets.h"
#include "toolchanger_addon.h"
#include "unit_conversions.h"
#include "webcam_selection.h"
#include "webcam_service_health.h"
#include "z_offset_persistence.h"

#ifdef __ANDROID__
#include "system/http_android.h"
#endif

#include <algorithm>
#include <cctype>
#include <thread>
#include <unordered_set>
#include <utility>

namespace helix {

bool probe_snapshot_reachable(const std::string& snapshot_url) {
#ifdef __ANDROID__
    if (needs_platform_tls(snapshot_url, HV_WITH_SSL)) {
        // The bridge gets the probe's total budget as one deadline over
        // connect, handshake and response, which bounds the HTTP worker it runs
        // on. The
        // platform bridge has no separate connect budget, and accepts any 2xx.
        std::string body;
        const bool ok =
            android::https_get_bytes(snapshot_url, HELIX_USER_AGENT, kSnapshotProbeTotalTimeoutSec,
                                     kMaxPlatformSnapshotBytes, body);
        if (!ok) {
            spdlog::debug("[Discovery] Snapshot probe of {} via platform TLS failed", snapshot_url);
        }
        return ok;
    }
#endif
    return probe_status_is_ok(snapshot_url);
}

bool probe_status_is_ok(const std::string& url, bool require_image) {
    auto req = std::make_shared<HttpRequest>();
    req->method = HTTP_GET;
    req->url = url;
    req->connect_timeout = kSnapshotProbeConnectTimeoutSec;
    req->timeout = kSnapshotProbeTotalTimeoutSec;
    // The status line is the whole answer: the request ends once the headers are
    // in, so an MJPEG stream's never-ending body is never read.
    int status = 0;
    int redirects = 0;
    std::string content_type;
    HttpRequest* raw = req.get();
    // Each redirect leg gets libhv's budgets afresh, so the probe holds its own
    // deadline over all of them.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(kSnapshotProbeTotalTimeoutSec);
    req->http_cb = [&status, &redirects, &content_type, raw,
                    deadline](HttpMessage* msg, http_parser_state state, const char*, size_t) {
        if (std::chrono::steady_clock::now() > deadline) {
            raw->Cancel();
            return;
        }
        if (state != HP_HEADERS_COMPLETE) {
            return;
        }
        status = static_cast<HttpResponse*>(msg)->status_code;
        // A redirect is followed (libhv's default), and its target's headers
        // arrive through this callback too; cancelling here would end the
        // request before the target is asked. libhv follows without a limit, so
        // a loop is cut off here.
        if (status >= 300 && status < 400) {
            if (++redirects > kProbeMaxRedirects) {
                raw->Cancel();
            }
            return;
        }
        content_type = msg->GetHeader("Content-Type");
        raw->Cancel();
    };
    requests::request(req);
    const bool is_image = text_io::to_lower(content_type).rfind("image/", 0) == 0;
    if (status == 200 && (!require_image || is_image)) {
        return true;
    }
    if (status == 200) {
        spdlog::debug("[Discovery] Probe of {} answered 200 with '{}', not an image", url,
                      content_type);
        return false;
    }
    // Distinguish the two failure shapes in the log: a status code means something
    // answered and said no; "no response" means connect or the response budget ran
    // out. The second is the one worth re-reading if a working camera is dropped.
    if (status != 0) {
        spdlog::debug("[Discovery] Probe of {} answered {}", url, status);
    } else {
        spdlog::debug("[Discovery] Probe of {} got no response within {}s (connect budget {}s)",
                      url, kSnapshotProbeTotalTimeoutSec, kSnapshotProbeConnectTimeoutSec);
    }
    return false;
}

bool probe_image_reachable(const std::string& url) {
#ifdef __ANDROID__
    if (needs_platform_tls(url, HV_WITH_SSL)) {
        return false;
    }
#endif
    return probe_status_is_ok(url, true);
}

bool probe_stream_reachable(const std::string& stream_url) {
#ifdef __ANDROID__
    if (needs_platform_tls(stream_url, HV_WITH_SSL)) {
        // The platform bridge reads a whole body, which a live stream never ends.
        spdlog::debug("[Discovery] Stream probe of {} skipped: no TLS for a headers-only read",
                      stream_url);
        return false;
    }
#endif
    return probe_status_is_ok(stream_url);
}

MoonrakerDiscoverySequence::MoonrakerDiscoverySequence(MoonrakerClient& client) : client_(client) {}

MoonrakerDiscoverySequence::~MoonrakerDiscoverySequence() {
    ++*webcam_generation_;
}

void MoonrakerDiscoverySequence::clear_cache() {
    heaters_.clear();
    sensors_.clear();
    fans_.clear();
    leds_.clear();
    filament_sensors_.clear();
    {
        std::lock_guard<std::mutex> lock(hardware_mutex_);
        hardware_ = PrinterDiscovery{};
    }
    discovery_completed_.store(false);
    // A webcam probe still running belongs to the printer this cache described.
    ++*webcam_generation_;
    MacroParamCache::instance().clear();
}

bool MoonrakerDiscoverySequence::is_stale() const {
    return client_.connection_generation() != discovery_generation_;
}

bool MoonrakerDiscoverySequence::is_current_sequence(uint64_t seq) const {
    return seq == discovery_sequence_;
}

void MoonrakerDiscoverySequence::mark_step(const char* request) {
    step_.store(request);
    step_sent_at_.store(std::chrono::steady_clock::now().time_since_epoch().count());
}

void MoonrakerDiscoverySequence::end_pass() {
    step_sent_at_.store(0);
}

bool MoonrakerDiscoverySequence::restart_if_stalled(std::chrono::steady_clock::time_point now,
                                                    std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(pass_mutex_);
    const auto sent_at = step_sent_at_.load();
    if (sent_at == 0) {
        return false;
    }
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::duration{now.time_since_epoch().count() - sent_at});
    if (waited <= limit * (1 << consecutive_restarts_)) {
        return false;
    }
    const char* step = step_.load();
    if (consecutive_restarts_ >= kMaxStallRestarts) {
        const uint64_t seq = discovery_sequence_;
        lock.unlock();
        fail_pass(seq,
                  fmt::format("Discovery made no progress waiting on {} after {} restarts", step,
                              kMaxStallRestarts),
                  now);
        return false;
    }
    ++consecutive_restarts_;
    const uint64_t seq = begin_pass_locked(on_complete_discovery_, on_error_discovery_);
    const int restart = consecutive_restarts_;
    lock.unlock();
    spdlog::warn("[Moonraker Client] Discovery has waited {}ms on {} with no result; starting it "
                 "again (restart {} of {})",
                 waited.count(), step, restart, kMaxStallRestarts);
    run_pass(seq);
    return true;
}

void MoonrakerDiscoverySequence::report_discovery_error(uint64_t seq, const std::string& reason) {
    helix::SharedCallback<void(const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lock(pass_mutex_);
        if (!is_current_sequence(seq)) {
            return;
        }
        end_pass();
        failed_passes_ = 0;
        cb = std::move(on_error_discovery_);
        on_error_discovery_ = nullptr;
        on_complete_discovery_ = nullptr;
    }
    if (cb) {
        cb(reason);
    }
}

std::chrono::milliseconds MoonrakerDiscoverySequence::retry_delay(int attempt) {
    constexpr std::chrono::milliseconds kFirst = std::chrono::seconds(5);
    constexpr std::chrono::milliseconds kLongest = std::chrono::seconds(60);
    std::chrono::milliseconds delay = kFirst;
    for (int i = 0; i < attempt && delay < kLongest; ++i) {
        delay *= 2;
    }
    return std::min(delay, kLongest);
}

void MoonrakerDiscoverySequence::fail_pass(uint64_t seq, const std::string& reason,
                                           std::chrono::steady_clock::time_point now) {
    helix::SharedCallback<void(const std::string&)> on_error;
    int failures = 0;
    std::chrono::milliseconds delay{0};
    {
        std::lock_guard<std::mutex> lock(pass_mutex_);
        if (!is_current_sequence(seq)) {
            return;
        }
        end_pass();
        failures = failed_passes_.fetch_add(1);
        if (on_error_discovery_) {
            on_error = std::move(on_error_discovery_);
            on_error_discovery_ = nullptr;
            on_complete_discovery_ = nullptr;
            failed_passes_ = 0;
        } else {
            delay = retry_delay(failures);
            retry_at_ = now + delay;
            retry_pending_ = true;
        }
    }
    if (failures == 0) {
        spdlog::error("[Moonraker Client] Discovery failed: {}", reason);
        client_.emit_event(MoonrakerEventType::DISCOVERY_FAILED, reason, true);
    }
    if (on_error) {
        on_error(reason);
        return;
    }
    spdlog::warn("[Moonraker Client] Discovery attempt {} ended: {}; trying again in {}s",
                 failures + 1, reason,
                 std::chrono::duration_cast<std::chrono::seconds>(delay).count());
}

void MoonrakerDiscoverySequence::send_required_request(
    uint64_t seq, const char* method, helix::SharedCallback<void(const json&)> on_reply) {
    client_.send_jsonrpc(
        method, json(), std::move(on_reply),
        [this, seq, method](const MoonrakerError& err) { on_step_failed(seq, method, err); },
        0, // default timeout
        failed_passes_ > 0);
}

void MoonrakerDiscoverySequence::on_step_failed(uint64_t seq, const char* method,
                                                const MoonrakerError& err) {
    if (is_stale() || !is_current_sequence(seq))
        return;
    // A lost link has its own message, and the next connection runs discovery again. When
    // it was Klippy that went away, notify_klippy_ready or restart_if_stalled() does.
    if (err.type == MoonrakerErrorType::CONNECTION_LOST)
        return;
    fail_pass(seq, fmt::format("{}: {}", method, err.message));
}

void MoonrakerDiscoverySequence::cancel_retry() {
    std::lock_guard<std::mutex> lock(pass_mutex_);
    retry_pending_ = false;
    failed_passes_ = 0;
}

bool MoonrakerDiscoverySequence::retry_if_due(std::chrono::steady_clock::time_point now) {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(pass_mutex_);
        if (!retry_pending_) {
            return false;
        }
        if (is_stale()) {
            // Another connection has begun, and runs discovery from its open.
            retry_pending_ = false;
            return false;
        }
        if (now < retry_at_) {
            return false;
        }
        consecutive_restarts_ = 0;
        seq = begin_pass_locked(on_complete_discovery_, nullptr);
    }
    run_pass(seq);
    return true;
}

uint64_t MoonrakerDiscoverySequence::begin_pass_locked(
    helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const std::string&)> on_error) {
    // Snapshot the connection generation for stale detection, and move the sequence on
    // so every reply still in flight for an earlier pass is stale.
    on_complete_discovery_ = std::move(on_complete);
    on_error_discovery_ = std::move(on_error);
    discovery_generation_.store(client_.connection_generation());
    retry_pending_ = false;
    return ++discovery_sequence_;
}

void MoonrakerDiscoverySequence::start(
    helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const std::string& reason)> on_error) {
    spdlog::debug("[Moonraker Client] Starting printer auto-discovery");
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(pass_mutex_);
        consecutive_restarts_ = 0;
        failed_passes_ = 0;
        seq = begin_pass_locked(std::move(on_complete), std::move(on_error));
    }
    run_pass(seq);
}

void MoonrakerDiscoverySequence::run_pass(uint64_t seq) {
    // Step 0: Identify ourselves to Moonraker to enable receiving notifications
    // Skip if we've already identified on this connection (e.g., wizard tested, then completed)
    if (identified_.load()) {
        spdlog::debug("[Moonraker Client] Already identified, skipping identify step");
        continue_discovery(seq);
        return;
    }

    json identify_params = {{"client_name", "HelixScreen"},
                            {"version", HELIX_VERSION},
                            {"type", "display"},
                            {"url", "https://github.com/helixscreen/helixscreen"}};

    mark_step("server.connection.identify");
    client_.send_jsonrpc(
        "server.connection.identify", identify_params,
        [this, seq](const json& identify_response) {
            if (is_stale() || !is_current_sequence(seq))
                return;

            if (identify_response.contains("result")) {
                auto conn_id = identify_response["result"].value("connection_id", 0);
                spdlog::info("[Moonraker Client] Identified to Moonraker (connection_id: {})",
                             conn_id);
                identified_.store(true);
                helix::moonraker_auth::mark_authorized();
            } else if (identify_response.contains("error")) {
                const MoonrakerError err = MoonrakerError::from_json_rpc(
                    identify_response["error"], "server.connection.identify");
                if (stop_for_refused_login(seq, err)) {
                    return;
                }
                // Log but continue - older Moonraker versions may not support this
                spdlog::warn("[Moonraker Client] Failed to identify: {}",
                             identify_response["error"].dump());
            }

            // Continue with discovery regardless of identify result
            continue_discovery(seq);
        },
        [this, seq](const MoonrakerError& err) {
            if (is_stale() || !is_current_sequence(seq))
                return;

            if (stop_for_refused_login(seq, err)) {
                return;
            }
            // Log but continue - identify is not strictly required
            spdlog::warn("[Moonraker Client] Identify request failed: {}", err.message);
            continue_discovery(seq);
        },
        0, // default timeout
        failed_passes_ > 0);
}

bool MoonrakerDiscoverySequence::stop_for_refused_login(uint64_t seq, const MoonrakerError& err) {
    if (!helix::moonraker_auth::is_unauthorized_error(err.code, err.message)) {
        return false;
    }
    spdlog::warn("[Moonraker Client] Moonraker refused the login: {}", err.message);
    if (helix::moonraker_auth::mark_unauthorized()) {
        client_.emit_event(helix::moonraker_event::login_refused());
    }
    report_discovery_error(seq, err.message);
    return true;
}

void MoonrakerDiscoverySequence::discover_power_devices() {
    // Fire-and-forget and silent: "Method not found" is expected on printers with
    // no power component. Runs in full discovery and in partial discovery when
    // Klippy is not ready, since power devices only need Moonraker.
    client_.send_jsonrpc(
        "machine.device_power.devices", json::object(),
        [](const json& response) {
            auto devices =
                std::make_shared<std::vector<PowerDevice>>(parse_power_devices(response));
            spdlog::info("[Moonraker Client] Power device detection: {} devices", devices->size());
            get_printer_state().capabilities_state().set_power_device_count(
                static_cast<int>(devices->size()));
            // Marshal to UI thread — set_devices creates LVGL subjects
            helix::ui::queue_update("PowerDeviceState::set_devices", [devices]() {
                helix::PowerDeviceState::instance().set_devices(*devices);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[Moonraker Client] Power device detection failed: {}", err.message);
            get_printer_state().capabilities_state().set_power_device_count(0);
        },
        0,     // default timeout
        true); // silent — suppress error toast

    client_.send_jsonrpc(
        "server.config", json::object(),
        [](const json& response) {
            helix::ui::queue_update(
                "PowerDeviceState::set_klipper_bound_devices",
                [bound = parse_klipper_bound_power_devices(response)]() mutable {
                    helix::PowerDeviceState::instance().set_klipper_bound_devices(std::move(bound));
                });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[Moonraker Client] Power device bindings unavailable: {}", err.message);
        },
        0, true);
}

void MoonrakerDiscoverySequence::discover_sensors() {
    // Fire-and-forget sensor detection via MoonrakerAPI (reuses its parsing logic).
    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::debug("[Moonraker Client] Sensor detection skipped — no API instance");
        return;
    }

    api->get_sensors(
        [](const std::vector<helix::SensorInfo>& sensors, const nlohmann::json& initial_values) {
            spdlog::info("[Moonraker Client] Sensor detection: {} sensors", sensors.size());
            get_printer_state().capabilities_state().set_sensor_count(
                static_cast<int>(sensors.size()));
            auto sensors_copy = std::make_shared<std::vector<helix::SensorInfo>>(sensors);
            auto values_copy = std::make_shared<nlohmann::json>(initial_values);
            helix::ui::queue_update("SensorState::set_sensors", [sensors_copy, values_copy]() {
                helix::SensorState::instance().set_sensors(*sensors_copy, *values_copy);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[Moonraker Client] Sensor detection failed: {}", err.message);
            get_printer_state().capabilities_state().set_sensor_count(0);
        });
}

// The model string wins over the host's own name: a firmware that publishes one
// is naming the machine, while printer.info reports whatever the rootfs was
// imaged with, which on a stock vendor image is a distro default shared by every
// unit of every model.
void MoonrakerDiscoverySequence::publish_identity_locked() {
    hardware_.set_hostname(reported_machine_name_.empty() ? reported_hostname_
                                                          : reported_machine_name_);
}

void MoonrakerDiscoverySequence::fetch_version_if_placeholder(uint64_t seq, const std::string& app,
                                                              const std::string& version) {
    if (helix::is_placeholder_version(version) && update_manager_listed_) {
        fetch_update_manager_version(seq, app);
    }
}

void MoonrakerDiscoverySequence::publish_versions_without_klippy(uint64_t seq,
                                                                 const json& server_info) {
    const auto moonraker_version =
        helix::json_util::safe_string(server_info, "moonraker_version", "unknown");
    bool listed = false;
    if (const json* components = helix::json_util::find_member(server_info, "components");
        components != nullptr && components->is_array()) {
        listed = std::find(components->begin(), components->end(), "update_manager") !=
                 components->end();
    }
    update_manager_listed_ = listed;
    {
        std::lock_guard<std::mutex> lock(hardware_mutex_);
        hardware_.set_moonraker_version(moonraker_version);
    }
    get_printer_state().set_moonraker_version(moonraker_version);
    fetch_version_if_placeholder(seq, "moonraker", moonraker_version);

    client_.send_jsonrpc(
        "printer.info", json::object(),
        [this, seq](const json& printer_response) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            const json* result = helix::json_util::find_member(printer_response, "result");
            if (result == nullptr)
                return;
            // Only the version: the rest of printer.info is discovery's to apply.
            const auto version =
                helix::json_util::safe_string(*result, "software_version", "unknown");
            {
                std::lock_guard<std::mutex> lock(hardware_mutex_);
                hardware_.set_software_version(version);
            }
            get_printer_state().set_klipper_version(version);
            fetch_version_if_placeholder(seq, "klipper", version);
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[Moonraker Client] printer.info while Klippy is not ready failed: {}",
                          err.message);
        },
        0,     // default timeout
        true); // silent: the Klipper version stays unknown
}

void MoonrakerDiscoverySequence::fetch_update_manager_version(uint64_t seq,
                                                              const std::string& app) {
    client_.send_jsonrpc(
        "machine.update.status", json::object(),
        [this, seq, app](const json& response) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            const json* result = helix::json_util::find_member(response, "result");
            const std::string version =
                result ? helix::version_from_update_status(*result, app) : std::string();
            if (version.empty())
                return;
            spdlog::debug("[Moonraker Client] {} version from update_manager: {}", app, version);
            const bool klipper = app == "klipper";
            {
                std::lock_guard<std::mutex> lock(hardware_mutex_);
                if (klipper)
                    hardware_.set_software_version(version);
                else
                    hardware_.set_moonraker_version(version);
            }
            if (klipper)
                get_printer_state().set_klipper_version(version);
            else
                get_printer_state().set_moonraker_version(version);
        },
        [app](const MoonrakerError& err) {
            spdlog::debug("[Moonraker Client] update_manager {} version query failed: {}", app,
                          err.message);
        },
        0,     // default timeout
        true); // silent: the version stays Unknown
}

// Read the hardware fields HelixScreen keeps out of a machine.system_info
// response. The same response also carries the camera service_state that
// detect_webcam() cross-checks, which is why one query feeds both.
void MoonrakerDiscoverySequence::parse_system_info(const json& sys_response) {
    // Extract distribution name: result.system_info.distribution.name
    if (sys_response.contains("result") && sys_response["result"].contains("system_info") &&
        sys_response["result"]["system_info"].contains("distribution") &&
        sys_response["result"]["system_info"]["distribution"].contains("name") &&
        sys_response["result"]["system_info"]["distribution"]["name"].is_string()) {
        std::string os_name =
            sys_response["result"]["system_info"]["distribution"]["name"].get<std::string>();
        {
            std::lock_guard<std::mutex> lock(hardware_mutex_);
            hardware_.set_os_version(os_name);
        }
        spdlog::debug("[Moonraker Client] OS version: {}", os_name);
    }
    if (sys_response.contains("result") && sys_response["result"].contains("system_info") &&
        sys_response["result"]["system_info"].contains("distribution") &&
        sys_response["result"]["system_info"]["distribution"].contains("codename") &&
        sys_response["result"]["system_info"]["distribution"]["codename"].is_string()) {
        std::string os_codename =
            sys_response["result"]["system_info"]["distribution"]["codename"].get<std::string>();
        {
            std::lock_guard<std::mutex> lock(hardware_mutex_);
            hardware_.set_os_codename(os_codename);
        }
        spdlog::debug("[Moonraker Client] OS codename: {}", os_codename);
    }

    // Extract CPU architecture from cpu_info.processor
    if (sys_response.contains("result") && sys_response["result"].contains("system_info") &&
        sys_response["result"]["system_info"].contains("cpu_info") &&
        sys_response["result"]["system_info"]["cpu_info"].contains("processor") &&
        sys_response["result"]["system_info"]["cpu_info"]["processor"].is_string()) {
        std::string cpu_arch =
            sys_response["result"]["system_info"]["cpu_info"]["processor"].get<std::string>();
        {
            std::lock_guard<std::mutex> lock(hardware_mutex_);
            hardware_.set_cpu_arch(cpu_arch);
        }
        spdlog::debug("[Moonraker Client] CPU architecture: {}", cpu_arch);
    }

    // Vendor forks publish the machine's own model name here; upstream
    // Moonraker does not send the field at all, so its absence is the norm.
    if (sys_response.contains("result") && sys_response["result"].contains("system_info") &&
        sys_response["result"]["system_info"].contains("machine_name") &&
        sys_response["result"]["system_info"]["machine_name"].is_string()) {
        std::string machine_name =
            sys_response["result"]["system_info"]["machine_name"].get<std::string>();
        if (!machine_name.empty()) {
            {
                std::lock_guard<std::mutex> lock(hardware_mutex_);
                reported_machine_name_ = machine_name;
                publish_identity_locked();
            }
            spdlog::info("[Moonraker Client] Machine name: {}", machine_name);
        }
    }
}

namespace {

/// Checks the auto-pick's addresses (webcam::check_auto_pick_reachable) and, when
/// nothing listed is usable and @p probe_local_endpoints, this machine's usual
/// camera ports. Blocks for up to the probes' budgets: an HTTP worker only. Once
/// @p current stops returning true the result will be dropped, so every probe
/// after that answers "no" at once and the worker is freed for other requests.
void check_webcams_reachable(std::vector<WebcamInfo>& cams, bool probe_local_endpoints,
                             const std::function<bool()>& current) {
    if (!current()) {
        return;
    }
    auto while_current = [&current](bool (*probe)(const std::string&)) {
        return [&current, probe](const std::string& url) { return current() && probe(url); };
    };
    // Guard against a stale ABSOLUTE webcam URL — e.g. an install-time-detected
    // LAN IP that has since changed via DHCP, or an IOT-subnet address unreachable
    // from here. A registered-but-dead entry otherwise wins over (and suppresses)
    // the localhost probe below, leaving the camera silently broken. Only the
    // auto-pick winner is checked: its snapshot first, then, for an MJPEG camera
    // whose snapshot does not answer, its stream (status line only), so a hung
    // snapshot endpoint never hides a live stream. Relative URLs are skipped: they
    // resolve against the Moonraker base and are the churn-immune case.
    auto chosen = webcam::check_auto_pick_reachable(cams, while_current(probe_snapshot_reachable),
                                                    while_current(probe_stream_reachable),
                                                    while_current(probe_image_reachable));
    if (!current()) {
        return;
    }
    if (chosen) {
        const WebcamInfo feed = webcam::feed_for(cams[*chosen]);
        spdlog::info("[Discovery] Webcam selected: name='{}' service='{}' "
                     "stream={} snapshot={} ({} listed)",
                     feed.name, feed.service.empty() ? "<unset>" : feed.service,
                     feed.stream_url.empty() ? "<none>" : feed.stream_url,
                     feed.snapshot_url.empty() ? "<none>" : feed.snapshot_url, cams.size());
    } else if (!probe_local_endpoints) {
        spdlog::info("[Discovery] No usable Moonraker webcam");
    } else {
        // No usable Moonraker webcam — probe local camera endpoints.
        // On the HTTP worker this runs on, never a detached std::thread:
        // thread creation crashes on resource-constrained ARM devices
        // (AD5M #724). These are loopback addresses, so an unbound port
        // is refused immediately and the common "no local camera" path
        // costs milliseconds. Runs once per discovery.
        spdlog::info("[Discovery] No usable Moonraker webcam, probing local camera...");
        static const char* probe_urls[] = {
            "http://127.0.0.1:8080/?action=snapshot",
            "http://127.0.0.1:8081/?action=snapshot",
            "http://127.0.0.1:4408/webcam/?action=snapshot",
        };
        bool found = false;
        for (const char* url : probe_urls) {
            if (!current()) {
                return;
            }
            spdlog::info("[Discovery] Probing camera at {}", url);
            // Same two-budget probe as the configured-webcam case above.
            // A local go2rtc is just as capable of needing a keyframe
            // wait, and an unbound loopback port is refused instantly,
            // so the longer response budget costs nothing here.
            if (probe_snapshot_reachable(url)) {
                spdlog::info("[Discovery] Local camera found at {}", url);
                // An unnamed snapshot-only entry: the auto-pick takes it
                // and a picker (which lists names) never offers it.
                WebcamInfo local;
                local.snapshot_url = url;
                cams.push_back(std::move(local));
                found = true;
                break;
            }
        }
        if (!found) {
            spdlog::info("[Discovery] No local camera found");
        }
    }
}

} // namespace

// Decide which webcams this printer has and publish the list.
//
// Three signals, cheapest first: the Moonraker webcam registry (is one
// CONFIGURED), systemd's view of the process that serves it (is it RUNNING),
// and an HTTP snapshot probe (is that address still right). Every enabled
// entry is kept — a camera view may be configured to show a specific one —
// and the two health checks mark an entry unavailable rather than dropping
// it, so the auto-pick (webcam::auto_pick) skips it and a picker can say why.
// Falls back to probing local camera endpoints when nothing in the registry
// is usable.
//
// @param service_state `service_state` out of machine.system_info, or an empty
//        object when that query failed - which reads as "assume available".
void MoonrakerDiscoverySequence::detect_webcam(json service_state, bool probe_local_endpoints) {
    const uint64_t generation = ++*webcam_generation_;
    client_.send_jsonrpc(
        "server.webcams.list", json::object(),
        [service_state = std::move(service_state), probe_local_endpoints, generation,
         webcam_generation = webcam_generation_](const json& response) {
            std::vector<WebcamInfo> cams;
            if (response.contains("result") && response["result"].contains("webcams")) {
                for (const auto& entry : response["result"]["webcams"]) {
                    WebcamInfo cam = webcam::parse_webcam_entry(entry);
                    if (!cam.enabled) {
                        spdlog::debug("[Discovery] Skipping disabled webcam '{}'", cam.name);
                        continue;
                    }
                    if (webcam::is_own_screen_webcam(cam)) {
                        spdlog::debug("[Discovery] Skipping our own screen webcam");
                        continue;
                    }
                    // Cross-check the SERVICE before the URL. server.webcams.list
                    // answers "is a webcam configured", never "is the thing
                    // serving it running": a crashed crowsnest leaves its entry
                    // behind, and because a stock crowsnest registers a RELATIVE
                    // snapshot_url the probe below deliberately skips it
                    // (prestonbrown/helixscreen#1351). machine.system_info's
                    // service_state closes that hole with no extra round trip.
                    // It fails OPEN — an unknown service or a missing
                    // service_state never hides a camera. See
                    // webcam_service_health.h.
                    std::string down_reason;
                    if (webcam::owning_service_is_down(entry, service_state, &down_reason)) {
                        spdlog::warn("[Discovery] Configured webcam '{}' unavailable: its "
                                     "camera service is not running [{}]",
                                     cam.name.empty() ? "<unnamed>" : cam.name, down_reason);
                        cam.unavailable_reason = "service not running: " + down_reason;
                    } else if (!webcam::is_mjpeg_service(cam.service)) {
                        spdlog::debug("[Discovery] Webcam '{}' service '{}' is not "
                                      "MJPEG-compatible: snapshot polling only",
                                      cam.name, cam.service.empty() ? "<unset>" : cam.service);
                    }
                    cams.push_back(std::move(cam));
                }
            }

            // The probes can take a hung endpoint's whole budget each, so they run
            // on an HTTP worker, never on this WebSocket thread, whose stall would
            // freeze status updates. A later discovery supersedes this one's result.
            helix::http::HttpExecutor::fast().submit([cams = std::move(cams), probe_local_endpoints,
                                                      generation,
                                                      current = webcam_generation]() mutable {
                check_webcams_reachable(cams, probe_local_endpoints, [&current, generation] {
                    return current->load() == generation;
                });
                // The worker never touches PrinterState: it can outlive it at
                // exit. The main thread publishes, and decides there whether a
                // newer detection or a teardown has superseded this result.
                helix::ui::queue_update(
                    "MoonrakerDiscoverySequence::publish_webcams",
                    [cams = std::move(cams), generation, current = std::move(current)]() mutable {
                        if (current->load() != generation) {
                            spdlog::debug("[Discovery] Webcam probe result superseded; dropped");
                            return;
                        }
                        get_printer_state().capabilities_state().set_webcams(std::move(cams));
                    });
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[Discovery] Webcam detection failed: {}", err.message);
            get_printer_state().capabilities_state().set_webcam_available(false);
        },
        0,     // default timeout
        true); // silent — webcams not always configured
}

namespace {
// How long discovery waits on machine.system_info before going on without
// it. A host that never answers must not stall discovery; a slow one under
// load still answers well inside this.
constexpr uint32_t kSystemInfoTimeoutMs = 5000;
} // namespace

void MoonrakerDiscoverySequence::continue_discovery(uint64_t seq) {
    // Step 1: Check Klippy readiness via server.info before querying printer objects.
    // When Klippy is in STARTUP state, printer.objects.list returns JSON-RPC error
    // -32601 "Method not found", causing confusing error toasts. Gate here instead.
    mark_step("server.info (Klippy gate)");
    client_.send_jsonrpc(
        "server.info", json(),
        [this, seq](const json& server_info_response) {
            if (is_stale() || !is_current_sequence(seq))
                return;

            // Extract klippy_state from response
            std::string klippy_state = "unknown";
            if (server_info_response.contains("result") &&
                server_info_response["result"].contains("klippy_state") &&
                server_info_response["result"]["klippy_state"].is_string()) {
                klippy_state = server_info_response["result"]["klippy_state"].get<std::string>();
            }

            spdlog::debug("[Moonraker Client] Klippy state gate check: {}", klippy_state);

            // Read here, ahead of the object list, because the filament backends
            // that ask it are created from that list.
            if (const json* result =
                    helix::json_util::find_member(server_info_response, "result")) {
                const bool takes_tools = helix::print_start::server_takes_tool_slots(*result);
                std::lock_guard<std::mutex> lock(hardware_mutex_);
                hardware_.set_server_takes_print_start_tools(takes_tools);
            }

            // Allow "ready" and "shutdown" — both have valid Klipper objects.
            // Abort on "startup", "error", or unknown states.
            if (klippy_state != "ready" && klippy_state != "shutdown") {
                std::string reason = fmt::format("Klippy not ready (state: {})", klippy_state);
                spdlog::warn("[Moonraker Client] {}", reason);

                // Partial discovery: power devices are Moonraker-managed, not Klipper-dependent.
                // Query them even when Klippy isn't ready so users can power on their printer.
                discover_power_devices();
                discover_sensors();
                if (const json* result =
                        helix::json_util::find_member(server_info_response, "result")) {
                    publish_versions_without_klippy(seq, *result);
                }

                // The gate also stops the subscription that would have carried
                // Klippy's state and reason, so fetch them: a config error at
                // connect has no other way to reach the recovery dialog.
                client_.poll_klippy_state_until_settled();

                // Deferred (retryable): notify_klippy_ready retries, and so does the
                // poll above once it sees Klippy settle.
                client_.emit_event(MoonrakerEventType::DISCOVERY_DEFERRED, reason, true);
                report_discovery_error(seq, reason);
                return;
            }

            // Klippy is ready/shutdown — proceed to query printer objects
            continue_discovery_objects(seq);
        },
        [this, seq](const MoonrakerError& err) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            // Klippy's state is unknown, so nothing after the gate can run.
            fail_pass(seq, fmt::format("server.info: {}", err.message));
        },
        0, // default timeout
        failed_passes_ > 0);
}

void MoonrakerDiscoverySequence::continue_discovery_objects(uint64_t seq) {
    // Step 2: Query available printer objects (no params required)
    // Silent=true to suppress error toast if Klippy goes away between gate and this call
    mark_step("printer.objects.list");
    client_.send_jsonrpc(
        "printer.objects.list", json(),
        [this, seq](const json& response) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            // Debug: Log raw response
            spdlog::debug("[Moonraker Client] printer.objects.list response: {}", response.dump());

            // Validate response
            if (!response.contains("result") || !response["result"].contains("objects")) {
                // Extract error message from response if available
                std::string error_reason = "Failed to query printer objects from Moonraker";
                if (response.contains("error") && response["error"].contains("message") &&
                    response["error"]["message"].is_string()) {
                    const auto raw_reason = response["error"]["message"].get<std::string>();
                    spdlog::error("[Moonraker Client] printer.objects.list failed: {}", raw_reason);
                    error_reason = MoonrakerError::extract_friendly_message(raw_reason);
                } else {
                    spdlog::error(
                        "[Moonraker Client] printer.objects.list failed: invalid response");
                    if (response.contains("error")) {
                        spdlog::error("[Moonraker Client]   Error details: {}",
                                      response["error"].dump());
                    }
                }

                fail_pass(seq, error_reason);
                return;
            }

            // Parse discovered objects into typed arrays
            const json& objects = response["result"]["objects"];
            parse_objects(objects);

            // Early hardware discovery callback - allows AMS/MMU backends to initialize
            // BEFORE the subscription response arrives, so they can receive initial state
            // naturally. invoke_hardware_discovered() copies hardware_ under lock to prevent
            // data races (#562, #777).
            //
            // A claim that depends on an object's status rather than its name is settled
            // first, so the callback never creates a backend the printer cannot serve. The
            // query goes to Klippy ahead of every later discovery request, so its reply
            // also precedes the subscription.
            json claim_query;
            {
                std::lock_guard<std::mutex> lock(hardware_mutex_);
                claim_query = hardware_.claim_status_query();
            }
            if (claim_query.empty()) {
                spdlog::debug("[Moonraker Client] Invoking early hardware discovery callback");
                invoke_hardware_discovered();
            } else {
                auto settle = [this, seq](const json& status) {
                    if (is_stale() || !is_current_sequence(seq))
                        return;
                    {
                        std::lock_guard<std::mutex> lock(hardware_mutex_);
                        hardware_.settle_status_claims(status);
                    }
                    spdlog::debug("[Moonraker Client] Invoking early hardware discovery callback");
                    invoke_hardware_discovered();
                };
                client_.send_jsonrpc(
                    "printer.objects.query", json{{"objects", claim_query}},
                    [settle](const json& reply) {
                        const json* status = nullptr;
                        auto result = reply.find("result");
                        if (result != reply.end() && result->is_object()) {
                            auto it = result->find("status");
                            if (it != result->end() && it->is_object()) {
                                status = &*it;
                            }
                        }
                        settle(status ? *status : json::object());
                    },
                    [settle](const MoonrakerError& err) {
                        spdlog::debug("[Moonraker Client] Claim status query failed: {}",
                                      err.message);
                        settle(json::object());
                    },
                    0,     // default timeout
                    true); // silent: an unanswered claim leaves the printer unclaimed
            }

            // Step 2: Get server information
            mark_step("server.info");
            send_required_request(seq, "server.info", [this, seq](const json& info_response) {
                if (is_stale() || !is_current_sequence(seq))
                    return;
                if (info_response.contains("result")) {
                    const json& result = info_response["result"];
                    update_manager_listed_ = false;
                    std::string klippy_version = result.value("klippy_version", "unknown");
                    auto moonraker_version = result.value("moonraker_version", "unknown");
                    {
                        std::lock_guard<std::mutex> lock(hardware_mutex_);
                        hardware_.set_moonraker_version(moonraker_version);
                    }

                    spdlog::debug("[Moonraker Client] Moonraker version: {}", moonraker_version);
                    spdlog::debug("[Moonraker Client] Klippy version: {}", klippy_version);

                    if (result.contains("components") && result["components"].is_array()) {
                        std::vector<std::string> components;
                        for (const auto& comp : result["components"]) {
                            if (comp.is_string()) {
                                components.push_back(comp.get<std::string>());
                            }
                        }
                        spdlog::debug("[Moonraker Client] Server components: {}",
                                      json(components).dump());

                        // Clear component-derived capability flags before scanning so
                        // switching to a printer that no longer has Spoolman/Timelapse
                        // installed correctly hides the corresponding UI rows. The flags
                        // get re-set below if the components are detected.
                        get_printer_state().set_timelapse_available(false);
                        get_printer_state().capabilities_state().set_job_queue_available(false);

                        // Check for Spoolman component and verify connection
                        bool has_spoolman_component =
                            std::find(components.begin(), components.end(), "spoolman") !=
                            components.end();
                        if (!has_spoolman_component) {
                            // Only an absent component clears the flag. Spoolman is
                            // deliberately NOT cleared unconditionally alongside
                            // Timelapse above: its value is confirmed by the async
                            // status RPC below, so a blind clear turns every
                            // rediscovery into a false->true flap. Rediscovery reruns
                            // mid-session on every notify_klippy_ready and every
                            // websocket reconnect, not only on the printer switch this
                            // clear was written for.
                            //
                            // SpoolmanManager observes the flag's EDGES: the falling
                            // one deletes its poll timer and drops the identity cache
                            // that supplies every slot's material and vendor. Nothing
                            // in the app re-verifies afterwards, and the one manual
                            // recheck (the Spoolman row in advanced_panel.xml) is
                            // itself hidden behind this same flag. A flap that failed
                            // to come back up left a connected Spoolman dark for five
                            // days on a K2 Plus (2026-08-24) — lanes showed unmanaged
                            // and the material dropdown came up empty.
                            get_printer_state().capabilities_state().set_spoolman_available(false);
                        } else {
                            spdlog::info("[Moonraker Client] Spoolman component detected, "
                                         "checking status...");
                            // Fire-and-forget status check - updates PrinterState async.
                            // Guarded like every sibling continuation in this cascade:
                            // without it a slow or failed reply from a SUPERSEDED pass
                            // overwrites the current pass's correct answer.
                            client_.send_jsonrpc(
                                "server.spoolman.status", json::object(),
                                [this, seq](const json& response) {
                                    if (is_stale() || !is_current_sequence(seq))
                                        return;
                                    bool connected = false;
                                    if (response.contains("result")) {
                                        connected =
                                            response["result"].value("spoolman_connected", false);
                                    }
                                    spdlog::info("[Moonraker Client] Spoolman status: connected={}",
                                                 connected);
                                    get_printer_state().capabilities_state().set_spoolman_available(
                                        connected);
                                },
                                [this, seq](const MoonrakerError& err) {
                                    if (is_stale() || !is_current_sequence(seq))
                                        return;
                                    spdlog::debug(
                                        "[Moonraker Client] Spoolman status check failed: {}",
                                        err.message);
                                    get_printer_state().capabilities_state().set_spoolman_available(
                                        false);
                                },
                                0,     // default timeout
                                true); // silent — Spoolman not always configured
                        }

                        // moonraker-timelapse is a Moonraker component (configured in
                        // moonraker.conf), not a Klipper object — so it never appears in
                        // printer.objects.list. Detect it here so users with a pre-existing
                        // install (MainsailOS, manual config) see the Settings row, not just
                        // those who ran the in-app install wizard.
                        bool has_timelapse_component =
                            std::find(components.begin(), components.end(), "timelapse") !=
                            components.end();
                        if (has_timelapse_component) {
                            spdlog::info("[Moonraker Client] Timelapse component detected");
                            // Card visibility must not depend on the settings
                            // fetch — surface the row immediately.
                            get_printer_state().set_timelapse_available(true);

                            // Fire-and-forget: seed the pre-print toggle default
                            // from the global moonraker-timelapse `enabled`
                            // setting. The plugin has no per-print concept, so a
                            // hardcoded-false default would silently disable a
                            // user's global timelapse on print start (#1094).
                            client_.send_jsonrpc(
                                "machine.timelapse.get_settings", json::object(),
                                [](const json& response) {
                                    bool enabled = false;
                                    if (response.contains("result")) {
                                        enabled = response["result"].value("enabled", false);
                                    }
                                    spdlog::info("[Moonraker Client] Timelapse global enabled={}",
                                                 enabled);
                                    get_printer_state().set_timelapse_plugin_enabled(enabled);
                                },
                                [](const MoonrakerError& err) {
                                    spdlog::debug(
                                        "[Moonraker Client] Timelapse settings fetch failed: {}",
                                        err.message);
                                    // Leave the default false — component exists
                                    // but settings unreadable.
                                },
                                0,     // default timeout
                                true); // silent — timelapse not always configured
                        }

                        // Moonraker ships job_queue as an optional component
                        // (commented out in stock moonraker.conf). Queue-mode
                        // affordances key off the capability flag this sets.
                        bool has_job_queue_component =
                            std::find(components.begin(), components.end(), "job_queue") !=
                            components.end();
                        if (has_job_queue_component) {
                            spdlog::info("[Moonraker Client] Job queue component detected");
                            get_printer_state().capabilities_state().set_job_queue_available(true);
                        }

                        update_manager_listed_ = std::find(components.begin(), components.end(),
                                                           "update_manager") != components.end();
                        fetch_version_if_placeholder(seq, "moonraker", moonraker_version);
                    }
                }

                // Fire-and-forget power device detection
                discover_power_devices();
                discover_sensors();

                // Step 3: Get printer information. Sent from machine.system_info's
                // reply or error, so detection sees its codename and CPU (#1881).
                auto query_printer_info = [this, seq]() {
                    mark_step("printer.info");
                    send_required_request(
                        seq, "printer.info", [this, seq](const json& printer_response) {
                            if (is_stale() || !is_current_sequence(seq))
                                return;
                            if (printer_response.contains("result")) {
                                const json& result = printer_response["result"];
                                auto hostname = result.value("hostname", "unknown");
                                std::string software_version;
                                bool kalico = false;
                                {
                                    std::lock_guard<std::mutex> lock(hardware_mutex_);
                                    reported_hostname_ = hostname;
                                    publish_identity_locked();
                                    hardware_.apply_printer_info(result);
                                    software_version = hardware_.software_version();
                                    kalico = hardware_.is_kalico();
                                }
                                const KlippyStatus status = parse_klippy_status(result);
                                const std::string& state = status.state;
                                const std::string& state_message = status.state_message;

                                if (kalico) {
                                    spdlog::info("[Moonraker Client] Kalico firmware detected");
                                }

                                spdlog::debug("[Moonraker Client] Printer hostname: {}", hostname);
                                spdlog::debug("[Moonraker Client] Klipper software version: {}",
                                              software_version);
                                // Klipper run from outside a git checkout reports "?".
                                fetch_version_if_placeholder(seq, "klipper", software_version);
                                if (!state_message.empty()) {
                                    spdlog::info("[Moonraker Client] Printer state: {}",
                                                 state_message);
                                }

                                // Seed klippy state from the printer.info response so
                                // shutdown/error at startup is recognised before any
                                // webhooks frame arrives.
                                //
                                // SEED only, never override: this RPC's response describes
                                // the printer as of when Moonraker answered, and discovery
                                // runs concurrently with live WebSocket traffic. Klipper can
                                // shut down between the request and the response, and the
                                // stale answer would then re-enable everything against a
                                // dead printer.
                                //
                                // Moonraker's own "disconnected" seeds SHUTDOWN: Klippy is
                                // not serving, which is what SHUTDOWN gates on.
                                const std::optional<KlippyState> seed =
                                    state == "disconnected" ? std::optional(KlippyState::SHUTDOWN)
                                                            : parse_klippy_state(state);
                                if (seed == KlippyState::SHUTDOWN || seed == KlippyState::ERROR) {
                                    spdlog::warn(
                                        "[Moonraker Client] Printer is in {} state at startup",
                                        state);
                                } else if (seed == KlippyState::STARTUP) {
                                    spdlog::info("[Moonraker Client] Printer is starting up");
                                }
                                if (seed) {
                                    get_printer_state().set_klippy_state_if_unseeded(*seed,
                                                                                     state_message);
                                }
                            }

                            // Step 4: Query configfile for accelerometer detection and macro fan
                            // analysis. Klipper's objects/list only returns objects with
                            // get_status() methods. Accelerometers (adxl345, lis2dw, mpu9250,
                            // resonance_tester) don't have get_status() since they're on-demand
                            // calibration tools. Must check configfile.config keys instead. Also
                            // query configfile.settings for macro fan analysis (M106/M107/M141).
                            client_.send_jsonrpc(
                                "printer.objects.query",
                                {{"objects",
                                  json::object(
                                      {{"configfile", json::array({"config", "settings"})}})}},
                                [this](const json& config_response) {
                                    if (config_response.contains("result") &&
                                        config_response["result"].contains("status") &&
                                        config_response["result"]["status"].contains(
                                            "configfile") &&
                                        config_response["result"]["status"]["configfile"].contains(
                                            "config")) {
                                        const auto& cfg = config_response["result"]["status"]
                                                                         ["configfile"]["config"];
                                        std::unordered_set<std::string> macros_snapshot;
                                        std::shared_ptr<PrinterDiscovery> configured_hardware;
                                        {
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            hardware_.parse_config_keys(cfg);
                                            macros_snapshot = hardware_.macros();
                                            configured_hardware =
                                                std::make_shared<PrinterDiscovery>(hardware_);
                                        }
                                        MacroParamCache::instance().populate_from_configfile(
                                            cfg, macros_snapshot);

                                        // The first sensor pass ran before the configfile arrived,
                                        // so the managers that read config sections
                                        // (accelerometers, which have no get_status(), a probe's
                                        // z_offset, input reactions) discover again on this one.
                                        // Main thread: discovery sets LVGL subjects.
                                        helix::ui::queue_update(
                                            "MoonrakerDiscoverySequence::continue_discovery_"
                                            "objects",
                                            [configured_hardware]() {
                                                helix::sensors::rediscover_from_config(
                                                    *configured_hardware);
                                            });

                                        // Update LED controller with configfile data (effect
                                        // targets + output_pin PWM + generic LED pin config)
                                        nlohmann::json cfg_copy = cfg;
                                        helix::ui::queue_update(
                                            "MoonrakerDiscoverySequence::continue_discovery_"
                                            "objects",
                                            [cfg_copy]() {
                                                auto& led_ctrl =
                                                    helix::led::LedController::instance();
                                                if (led_ctrl.is_initialized()) {
                                                    led_ctrl.apply_configfile(cfg_copy);
                                                }
                                            });
                                    }

                                    // Analyze M106/M107/M141 macros from configfile.settings to
                                    // detect output_pin fan roles. Write role hints as default
                                    // display names (only when no custom name already exists).
                                    if (config_response.contains("result") &&
                                        config_response["result"].contains("status") &&
                                        config_response["result"]["status"].contains(
                                            "configfile") &&
                                        config_response["result"]["status"]["configfile"].contains(
                                            "settings")) {
                                        const auto& settings =
                                            config_response["result"]["status"]["configfile"]
                                                           ["settings"];

                                        // Build volume from the [stepper_*] travel limits. This is
                                        // the only place it can be filled before discovery
                                        // completes: the safety-limits fetch that also writes it is
                                        // kicked off from the discovery-complete handler, i.e.
                                        // after PrinterDetector::auto_detect() has already run and
                                        // read an empty volume. Two thirds of the printer database
                                        // discriminate on build_volume_range, so detection was
                                        // declining without its single most decisive input.
                                        //
                                        // Pure data write under the same mutex the config parse
                                        // above takes — no LVGL and no subject is touched here. The
                                        // API-side fetch still runs later and still calls
                                        // notify_build_volume_changed(), so any UI that observes
                                        // the volume is refreshed from the main thread as before.
                                        {
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            hardware_.parse_build_volume(settings);
                                            hardware_.parse_extruder_dimensions(settings);
                                            hardware_.parse_fit_limits(settings);
                                            spdlog::debug(
                                                "[Discovery] Fit-check limits: {}",
                                                helix::json_util::safe_dump(helix::fit_machine_json(
                                                    *hardware_.fit_machine())));
                                            hardware_.parse_leveling_probe_points(settings);
                                            hardware_.parse_probe_xy_offset(settings);
                                            hardware_.parse_z_position_endstop(settings);
                                            hardware_.parse_start_macro_injection(settings);
                                        }

                                        // Which macros take the host down with them.
                                        // A confirmation keyed on the macro's own name
                                        // cannot see a wrapped restart, and the wrapped
                                        // case ships: ZMOD's AUTO_FULL_BED_LEVEL, bound
                                        // to our "Bed Level" button, reaches SAVE_CONFIG
                                        // through _SAVE_CONFIG. Resolve it from the
                                        // printer's own config rather than a name list.
                                        {
                                            auto restarting =
                                                helix::analyze_host_restarting_macros(settings);
                                            // The halting family is walked separately: a
                                            // macro wrapping M112 leaves the host DOWN,
                                            // and a dropped rpc from one of those must
                                            // not promise a restart that is not coming.
                                            auto halting =
                                                helix::analyze_host_halting_macros(settings);
                                            if (!restarting.empty() || !halting.empty()) {
                                                spdlog::debug(
                                                    "[Discovery] {} macro(s) reach a host "
                                                    "restart, {} reach a host halt",
                                                    restarting.size(), halting.size());
                                            }
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            hardware_.set_host_restarting_macros(
                                                std::move(restarting));
                                            hardware_.set_host_halting_macros(std::move(halting));
                                            hardware_.set_led_driving_macros(
                                                helix::analyze_led_driving_macros(settings));
                                            hardware_.set_skip_wrappers(
                                                helix::skip_wrappers::wrappable(settings),
                                                helix::skip_wrappers::active(settings));
                                            hardware_.parse_sensor_toggle_command(settings);
                                            hardware_.parse_screws_tilt_builtin(settings);
                                        }

                                        helix::MacroFanAnalyzer analyzer;
                                        auto macro_result = analyzer.analyze(settings);

                                        // Record the chamber cooling fan's configured resting/off
                                        // target. M141 S0 resets the cooling fan to this value
                                        // (35°C on the K2), and a deliberate set equal to it is
                                        // wire-identical; recognizing it lets the chamber label
                                        // that state Resting (auto) rather than misreading the fan
                                        // target as a deliberate "Maintaining" set. Klipper
                                        // lowercases section names in configfile.settings, so
                                        // lowercase the fan's object name for the lookup. Stored on
                                        // hardware_ and read in PrinterState::set_hardware (same
                                        // path as the cooling-fan name).
                                        {
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            std::string fan = hardware_.chamber_cooling_fan_name();
                                            if (!fan.empty()) {
                                                std::string key = fan;
                                                key = helix::text_io::to_lower(key);
                                                if (settings.contains(key) &&
                                                    settings[key].contains("target_temp") &&
                                                    settings[key]["target_temp"].is_number()) {
                                                    int resting_deci = helix::units::to_decidegrees(
                                                        settings[key]["target_temp"].get<double>());
                                                    hardware_.set_chamber_fan_resting_deci(
                                                        resting_deci);
                                                    spdlog::debug(
                                                        "[Discovery] Chamber cooling fan '{}' "
                                                        "resting target: {} deci",
                                                        fan, resting_deci);
                                                }
                                            }
                                        }

                                        {
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            hardware_.parse_configured_tool_numbers(settings);
                                        }

                                        // Record each fan's configured max_power. Klipper reports
                                        // `speed` as last_fan_value = value * max_power, so the UI
                                        // divides it back out to show the logical fraction (a
                                        // full-on heater_fan with max_power: 0.5 should read 100%,
                                        // not 50% — matching Mainsail). Section names in
                                        // configfile.settings are lowercased by Klipper; store
                                        // keyed the same way so PrinterFanState::normalize_speed()
                                        // (lowercased lookup) matches.
                                        {
                                            std::lock_guard<std::mutex> lock(hardware_mutex_);
                                            for (const auto& [section, cfg_vals] :
                                                 settings.items()) {
                                                const auto kind = hw::classify_object(section).kind;
                                                const bool is_fan_section =
                                                    kind == hw::ObjectKind::Fan ||
                                                    kind == hw::ObjectKind::HeaterFan ||
                                                    kind == hw::ObjectKind::GenericFan ||
                                                    kind == hw::ObjectKind::ControllerFan ||
                                                    kind == hw::ObjectKind::TemperatureFan;
                                                if (!is_fan_section || !cfg_vals.is_object() ||
                                                    !cfg_vals.contains("max_power") ||
                                                    !cfg_vals["max_power"].is_number()) {
                                                    continue;
                                                }
                                                double mp = cfg_vals["max_power"].get<double>();
                                                if (mp <= 0.0 || mp >= 1.0) {
                                                    continue; // 1.0 (or invalid) means no scaling
                                                }
                                                hardware_.set_fan_max_power(section, mp);
                                                spdlog::debug("[Discovery] Fan '{}' max_power: {}",
                                                              section, mp);
                                            }
                                            hardware_.set_fan_tachometers(
                                                helix::fan_tach::map_from_config(settings));
                                            hardware_.set_heater_fans(
                                                helix::fan_heaters::map_from_config(settings));
                                            for (const auto& t : hardware_.fan_tachometers()) {
                                                spdlog::debug(
                                                    "[Discovery] Tachometer {}.{} -> '{}'",
                                                    t.object, t.field, t.fan);
                                            }
                                        }

                                        auto* config = Config::get_instance();
                                        if (!macro_result.role_hints.empty()) {
                                            for (const auto& [obj_name, role] :
                                                 macro_result.role_hints) {
                                                std::string key =
                                                    config->df() + "fans/names/" + obj_name;
                                                if (config->get<std::string>(key, "").empty()) {
                                                    config->set(key, role);
                                                    spdlog::debug("[Discovery] Wrote macro fan "
                                                                  "role hint: {} -> {}",
                                                                  obj_name, role);
                                                }
                                            }
                                        }
                                    }
                                },
                                [](const MoonrakerError& err) {
                                    // Configfile query failed - not critical, continue with
                                    // discovery
                                    spdlog::debug("[Moonraker Client] Configfile query failed, "
                                                  "continuing: {}",
                                                  err.message);
                                },
                                0, // default timeout
                                failed_passes_ > 0);

                            // Step 5: Query MCU information for printer detection
                            // Find all MCU objects (e.g., "mcu", "mcu EBBCan", "mcu rpi")
                            std::vector<std::string> mcu_objects;
                            {
                                std::lock_guard<std::mutex> lock(hardware_mutex_);
                                mcu_objects = hardware_.mcus();
                            }

                            if (mcu_objects.empty()) {
                                spdlog::debug(
                                    "[Moonraker Client] No MCU objects found, skipping MCU query");
                                // Continue to subscription step
                                complete_discovery_subscription(seq);
                                return;
                            }

                            // Query all MCU objects in parallel using a shared counter
                            auto pending_mcu_queries =
                                std::make_shared<std::atomic<size_t>>(mcu_objects.size());
                            mark_step("the MCU queries");
                            auto mcu_results = std::make_shared<
                                std::vector<std::pair<std::string, std::string>>>();
                            auto mcu_version_results = std::make_shared<
                                std::vector<std::pair<std::string, std::string>>>();
                            auto mcu_results_mutex = std::make_shared<std::mutex>();

                            for (const auto& mcu_obj : mcu_objects) {
                                json mcu_query = {{mcu_obj, nullptr}};
                                client_.send_jsonrpc(
                                    "printer.objects.query", {{"objects", mcu_query}},
                                    [this, seq, mcu_obj, pending_mcu_queries, mcu_results,
                                     mcu_version_results,
                                     mcu_results_mutex](const json& mcu_response) {
                                        if (is_stale() || !is_current_sequence(seq))
                                            return;
                                        std::string chip_type;
                                        std::string mcu_version;

                                        // Extract MCU chip type and version from response
                                        if (mcu_response.contains("result") &&
                                            mcu_response["result"].contains("status") &&
                                            mcu_response["result"]["status"].contains(mcu_obj)) {
                                            const json& mcu_data =
                                                mcu_response["result"]["status"][mcu_obj];

                                            if (mcu_data.contains("mcu_constants") &&
                                                mcu_data["mcu_constants"].is_object() &&
                                                mcu_data["mcu_constants"].contains("MCU") &&
                                                mcu_data["mcu_constants"]["MCU"].is_string()) {
                                                chip_type = mcu_data["mcu_constants"]["MCU"]
                                                                .get<std::string>();
                                                spdlog::debug(
                                                    "[Moonraker Client] Detected MCU '{}': {}",
                                                    mcu_obj, chip_type);
                                            }

                                            // Extract mcu_version for About section
                                            if (mcu_data.contains("mcu_version") &&
                                                mcu_data["mcu_version"].is_string()) {
                                                mcu_version =
                                                    mcu_data["mcu_version"].get<std::string>();
                                                spdlog::debug(
                                                    "[Moonraker Client] MCU '{}' version: {}",
                                                    mcu_obj, mcu_version);
                                            }
                                        }

                                        // Store results thread-safely
                                        {
                                            std::lock_guard<std::mutex> lock(*mcu_results_mutex);
                                            if (!chip_type.empty()) {
                                                mcu_results->push_back({mcu_obj, chip_type});
                                            }
                                            if (!mcu_version.empty()) {
                                                mcu_version_results->push_back(
                                                    {mcu_obj, mcu_version});
                                            }
                                        }

                                        // Check if all queries complete
                                        if (pending_mcu_queries->fetch_sub(1) == 1) {
                                            // All MCU queries complete - populate mcu and mcu_list
                                            std::vector<std::string> mcu_list;
                                            std::string primary_mcu;

                                            // Sort results to ensure consistent ordering (primary
                                            // "mcu" first)
                                            std::lock_guard<std::mutex> lock(*mcu_results_mutex);
                                            auto sort_mcu_first = [](const auto& a, const auto& b) {
                                                // "mcu" comes first, then alphabetical
                                                if (a.first == "mcu")
                                                    return true;
                                                if (b.first == "mcu")
                                                    return false;
                                                return a.first < b.first;
                                            };
                                            std::sort(mcu_results->begin(), mcu_results->end(),
                                                      sort_mcu_first);
                                            std::sort(mcu_version_results->begin(),
                                                      mcu_version_results->end(), sort_mcu_first);

                                            for (const auto& [obj_name, chip] : *mcu_results) {
                                                mcu_list.push_back(chip);
                                                if (obj_name == "mcu" && primary_mcu.empty()) {
                                                    primary_mcu = chip;
                                                }
                                            }

                                            // Update hardware discovery with MCU info
                                            {
                                                std::lock_guard<std::mutex> lock(hardware_mutex_);
                                                hardware_.set_mcu(primary_mcu);
                                                hardware_.set_mcu_list(mcu_list);
                                                hardware_.set_mcu_versions(*mcu_version_results);
                                            }

                                            if (!primary_mcu.empty()) {
                                                spdlog::info("[Moonraker Client] Primary MCU: {}",
                                                             primary_mcu);
                                            }
                                            if (mcu_list.size() > 1) {
                                                spdlog::info("[Moonraker Client] All MCUs: {}",
                                                             json(mcu_list).dump());
                                            }

                                            // Continue to subscription step
                                            complete_discovery_subscription(seq);
                                        }
                                    },
                                    [this, seq, mcu_obj,
                                     pending_mcu_queries](const MoonrakerError& err) {
                                        if (is_stale() || !is_current_sequence(seq))
                                            return;

                                        spdlog::warn(
                                            "[Moonraker Client] MCU query for '{}' failed: {}",
                                            mcu_obj, err.message);

                                        // Check if all queries complete (even on error)
                                        if (pending_mcu_queries->fetch_sub(1) == 1) {
                                            // Continue to subscription step even if some MCU
                                            // queries failed
                                            complete_discovery_subscription(seq);
                                        }
                                    },
                                    0, // default timeout
                                    failed_passes_ > 0);
                            }
                        });
                };

                // Fire-and-forget webcam detection - independent of components list.
                // Runs on every build: a platform without a camera widget still
                // reads the registered snapshot URL for the QR scanner's snapshot
                // polling, and a stock K1 serves its camera on loopback without
                // registering it (prestonbrown/helixscreen#1788).
                //
                // machine.system_info is fetched first because it feeds two
                // consumers: the OS/CPU hardware fields, and the camera
                // service_state the webcam decision cross-checks (#1351). A failed
                // query is fatal for neither — webcam detection still runs, with an
                // empty service_state that reads as "assume available".
                const bool probe_local_cameras = webcam::should_probe_local_cameras(
                    helix::board::current_info().local_camera_probe_safe,
                    extract_host_from_websocket_url(client_.get_last_url()));
                mark_step("machine.system_info");
                client_.send_jsonrpc(
                    "machine.system_info", json::object(),
                    [this, seq, probe_local_cameras, query_printer_info](const json& sys_response) {
                        if (is_stale() || !is_current_sequence(seq))
                            return;
                        parse_system_info(sys_response);
                        query_printer_info();
                        detect_webcam(webcam::extract_service_state(sys_response),
                                      probe_local_cameras);
                    },
                    [this, seq, probe_local_cameras,
                     query_printer_info](const MoonrakerError& err) {
                        if (is_stale() || !is_current_sequence(seq))
                            return;
                        spdlog::info("[Moonraker Client] machine.system_info query failed, "
                                     "continuing without OS/CPU fields: {}",
                                     err.message);
                        query_printer_info();
                        detect_webcam(json::object(), probe_local_cameras);
                    },
                    kSystemInfoTimeoutMs,
                    true); // silent: a slow or absent reply only costs the OS/CPU fields
            });
        },
        [this, seq](const MoonrakerError& err) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            fail_pass(seq, fmt::format("printer.objects.list: {}", err.message));
        },
        0,   // default timeout
        true // silent — suppress error toast (Klippy gate already checked)
    );
}

json MoonrakerDiscoverySequence::build_subscription_objects(const PrinterDiscovery& hw) {
    json subscription_objects;

    // Core non-optional objects — narrow each to the fields HelixScreen
    // parsers actually read. Klipper publishes notify_status_update on every
    // subscribed-field change, and several of these (toolhead, gcode_move,
    // motion_report) update on every motion step (~100Hz during a print) —
    // nullptr would have us receiving every internal field per step.
    // Power-loss recovery and the structured pause cause add their own
    // print_stats / virtual_sdcard fields below.
    subscription_objects["print_stats"] =
        json::array({"state", "filename", "filament_used", "print_duration", "total_duration",
                     "estimated_time", "info", "message"});
    // virtual_sdcard.progress drives the progress bar. layer / layer_count
    // are the FALLBACK source for layer tracking — preferred source is
    // print_stats.info.{current_layer,total_layer} (slicer-supplied via
    // SET_PRINT_STATS_INFO), with virtual_sdcard.layer / layer_count taking
    // over when info isn't populated. PrinterPrintState reads both.
    // is_active distinguishes "paused but resumable" from "paused but
    // SD playback was deactivated" (Snapmaker U1 dirty-bed exception,
    // level-2 aborts, post-SDCARD_RESET_FILE). prepare_for_resume reads
    // it to decide between RESUME and "Restart from beginning?" UX.
    // file_position: the byte the print stands on, which names the start-
    // sequence step running on a printer whose slicer inlines it
    // (PrintStartCollector). It moves exactly when progress does, so it adds
    // no frames.
    subscription_objects["virtual_sdcard"] =
        json::array({"progress", "layer", "layer_count", "is_active", "file_position"});
    subscription_objects["toolhead"] =
        json::array({"position", "homed_axes", "kinematics", "extruder", "max_velocity",
                     "axis_minimum", "axis_maximum"});
    subscription_objects["gcode_move"] =
        json::array({"gcode_position", "speed", "speed_factor", "extrude_factor", "homing_origin"});
    subscription_objects["motion_report"] =
        json::array({"live_position", "live_velocity", "live_extruder_velocity"});
    subscription_objects["display_status"] = json::array({"message", "progress"});

    // system_stats was previously subscribed with nullptr but no parser ever
    // reads it — drop the subscription entirely. (idle_timeout IS subscribed
    // below with a narrowed ["state"] field; PrinterCalibrationState reads it.)

    // Klipper firmware state (shutdown/error detection + state_message)
    subscription_objects["webhooks"] = json::array({"state", "state_message"});

    // Pause/resume state (PAUSE/RESUME gcode) — PrinterState::is_paused() reads this.
    subscription_objects["pause_resume"] = json::array({"is_paused"});

    // Every discovered object is subscribed with the fields its kind reads
    // (hw::status_fields); Klipper streams a notification per changed field, so
    // each kind is narrowed to what the parsers consume. Humidity rides on every
    // temperature kind because Moonraker omits it for sensors that do not report
    // it. An extruder also carries pressure advance, which the tuning screens
    // read back as the truth of what is in effect, and the fitted nozzle's
    // diameter and flow type, which the fit check prefers to the config's where
    // the firmware reports them (a field an object lacks comes back null or not
    // at all). Probes are subscribed below through the sensor managers, whose
    // fields vary per probe type.
    for (const auto& [name, kind] : hw.object_kinds()) {
        const auto fields = helix::hw::status_fields(kind);
        if (fields.empty()) {
            continue;
        }
        if (fields.size() == 1 && fields.front() == "*") {
            subscription_objects[name] = nullptr;
        } else if (kind == helix::hw::ObjectKind::Heater && is_extruder_name(name)) {
            static const json extruder_fields =
                json::array({"temperature", "target", "power", "pressure_advance",
                             "nozzle_diameter", "nozzle_volume_type"});
            subscription_objects[name] = extruder_fields;
        } else {
            json list = json::array();
            for (const auto field : fields) {
                list.push_back(std::string(field));
            }
            subscription_objects[name] = std::move(list);
        }
    }

    // Bed mesh (for 3D visualization). MoonrakerAdvancedAPI reads only the
    // profile/topology fields; the rest of `bed_mesh` is internal state.
    subscription_objects["bed_mesh"] = json::array(
        {"profile_name", "probed_matrix", "mesh_min", "mesh_max", "mesh_params", "profiles"});

    // Leveling-skip gates and flags (include/preprint_skip_wrappers.h).
    const json skip_fields = helix::skip_wrappers::status_fields(hw.skip_active(), hw.has_z_tilt());
    for (auto it = skip_fields.begin(); it != skip_fields.end(); ++it) {
        subscription_objects[it.key()] = it.value();
    }

    // Exclude object (for mid-print object exclusion). PrinterState reads
    // excluded_objects + objects (with name/center/polygon) + current_object.
    subscription_objects["exclude_object"] =
        json::array({"objects", "excluded_objects", "current_object"});

    // Manual probe (Z-offset calibration). PrinterCalibrationState reads
    // is_active + z_position.
    subscription_objects["manual_probe"] = json::array({"is_active", "z_position"});

    // Stepper enable state (for motor enabled/disabled detection on M84).
    subscription_objects["stepper_enable"] = json::array({"steppers"});

    // idle_timeout (Klipper's canonical busy flag). state == "Printing" for the
    // full duration of ANY blocking op (G28, BED_MESH_CALIBRATE, QGL,
    // PROBE_ACCURACY, long macro) issued from idle. PrinterCalibrationState reads
    // idle_timeout.state to drive the "blocking non-print operation" signal.
    // Narrowed to the single `state` field to avoid needless notifications.
    subscription_objects["idle_timeout"] = json::array({"state"});

    // Filament systems (Happy Hare, AFC, AD5X IFS, CFS, ACE, Snapmaker, QIDI Box,
    // OpenAMS): each backend owns which objects it reads and which fields of them,
    // and answers only for its own printer. Subscribing a field-less object costs
    // Klipper serialization on every tick, so the backends narrow where they can.
    // Merged, because a backend may add fields to a core object (a U1's extruders).
    subscription_objects =
        merge_subscription_objects(subscription_objects, AmsBackend::required_status_objects(hw));

    // Firmware that keeps the authoritative z-offset outside gcode_move needs
    // whatever object stores it; without this the Z-offset row reads 0.000
    // whenever such a printer is idle. See include/z_offset_persistence.h.
    for (const auto& obj : helix::zoffset::required_status_objects(hw)) {
        subscription_objects[obj] = nullptr;
    }

    // Firmware that reports faults as structured codes keeps the standing
    // list in its own status object; a fault that survived a restart is never
    // printed to the console again, so without this subscription it stays
    // invisible. See include/firmware_fault_codes.h.
    for (const auto& obj : helix::faultcodes::required_status_objects(hw)) {
        subscription_objects[obj] = nullptr;
    }

    // Firmware that keeps pre-print option settings itself holds them in its
    // own status object; they seed the print dialog's toggles. A key another
    // block also subscribes is one entry. See include/pre_print_preferences.h.
    for (const auto& obj : helix::preprint_prefs::required_status_objects(hw)) {
        subscription_objects[obj] = nullptr;
    }

    // Firmware that reports a removable enclosure top fitted keeps the reading
    // in its own status object; the home panel's printer picture follows it.
    // Chamber air control can read further fields of that same object, so both
    // are unioned rather than assigned: an assignment would keep only the later
    // module's fields. See include/enclosure_top.h and include/chamber_air_modes.h.
    subscription_objects = helix::merge_subscription_objects(
        subscription_objects, helix::enclosure_top::required_status_objects(hw));
    subscription_objects = helix::merge_subscription_objects(
        subscription_objects, helix::chamber_air::required_status_objects(hw));

    // Firmware that keeps a z-offset PER TOOL needs whatever object stores it.
    // Empty for klipper-toolchanger, whose offsets ride on the `tool T*`
    // objects requested above; a machine keeping all four on one macro needs
    // that macro, and without it its selector would show nothing forever.
    // See include/tool_offsets.h.
    for (const auto& obj : helix::tool_offsets::required_status_objects(hw)) {
        subscription_objects[obj] = nullptr;
    }

    // Chamber-heater backend surfaces (diagnostics object + filter fan pin).
    // See include/chamber_heater_backend.h.
    for (const auto& obj : helix::chamber::required_status_objects(hw.chamber_diagnostics_object(),
                                                                   hw.chamber_filter_fan_pin())) {
        subscription_objects[obj] = nullptr;
    }

    // Power-loss recovery and the structured pause cause: each module owns
    // which fields its firmwares need, including fields on the core objects
    // above, so they are merged rather than assigned.
    subscription_objects =
        merge_subscription_objects(subscription_objects, helix::plr_required_status_fields(hw));
    subscription_objects = merge_subscription_objects(
        subscription_objects, helix::pause_descriptor::required_status_fields(hw));

    // Each sensor manager owns the subscriptions beyond its kinds' table fields
    // (a probe's fields vary per probe type).
    for (auto* manager : helix::sensors::sensor_managers()) {
        subscription_objects =
            merge_subscription_objects(subscription_objects, manager->extra_subscriptions(hw));
    }

    // Toolchanger + per-tool objects. AmsBackendToolchanger reads
    // status/tool_number/tool_numbers; discovery orders the tools by
    // tool_names; ToolState reads tool active/mounted/
    // detect_state + gcode_*_offset + extruder + fan.
    if (hw.has_tool_changer()) {
        subscription_objects["toolchanger"] =
            json::array({"status", "tool_number", "tool_numbers", "tool_names"});
        static const json tool_fields =
            json::array({"active", "mounted", "detect_state", "gcode_x_offset", "gcode_y_offset",
                         "gcode_z_offset", "extruder", "fan"});
        for (const auto& tool_name : hw.tool_names()) {
            subscription_objects["tool " + tool_name] = tool_fields;
        }
    }

    // Tool-changer add-ons (dock sensors, feeder). The module owns which
    // machines have them and what their objects are called.
    for (const auto& object : helix::toolchanger_addon::required_status_objects(hw)) {
        subscription_objects[object] = nullptr;
    }

    // Scheduled layer pause: the macro whose variables hold the schedule.
    // See include/layer_pause.h.
    for (const auto& obj : helix::layer_pause::required_status_objects(hw)) {
        subscription_objects[obj] = json::array({"pause_next_layer", "pause_at_layer"});
    }

    // Firmware retraction. PrinterCalibrationState reads the four tunable
    // fields; the rest of the firmware_retraction object is static.
    if (hw.has_firmware_retraction()) {
        subscription_objects["firmware_retraction"] = json::array(
            {"retract_length", "retract_speed", "unretract_extra_length", "unretract_speed"});
    }

    // Print start macros — only the boolean flags PrintStartCollector reads.
    // Other variables on these macros (slicer args, profile names, etc.) are
    // irrelevant to the start-detection logic.
    subscription_objects["gcode_macro _START_PRINT"] = json::array({"print_started"});
    subscription_objects["gcode_macro START_PRINT"] = json::array({"preparation_done"});
    subscription_objects["gcode_macro _HELIX_STATE"] = json::array({"print_started"});

    // The active print-start profile may declare a status object that carries
    // structured pre-print phase state. The profile owns which object (and
    // field) that is — this only subscribes whatever it asks for, so a
    // firmware that publishes its phases that way needs a JSON edit, not a
    // code change.
    {
        const std::string printer_type = get_printer_state().profile_state().printer_type();
        if (!printer_type.empty()) {
            const std::string profile_name = PrinterDetector::get_print_start_profile(printer_type);
            if (!profile_name.empty()) {
                auto profile = PrintStartProfile::load(profile_name);
                for (const auto& object : profile->required_status_objects()) {
                    subscription_objects[object] = nullptr;
                }
            }
        }
    }

    return subscription_objects;
}

void MoonrakerDiscoverySequence::complete_discovery_subscription(uint64_t seq) {
    // Snapshot hardware_ once under lock for all reads in this method (#777)
    PrinterDiscovery hw;
    {
        std::lock_guard<std::mutex> lock(hardware_mutex_);
        hw = hardware_;
    }

    // Step 5: Subscribe to all discovered objects + core objects. The pure
    // helper builds the full objects map; per-section logging stays here.
    json subscription_objects = build_subscription_objects(hw);

    // A matched z-offset persistence provider (ZMOD, Forge-X, Helper-Script's
    // save-zoffset) owns offset storage. "Save Z Offset" must stand down or
    // its probe fold double-applies on every restart
    // (prestonbrown/helixscreen#1401). One capability question - no vendor
    // name reaches this file.
    if (helix::zoffset::firmware_persists_z_offset(hw)) {
        get_printer_state().set_z_offset_external_persistence(
            helix::zoffset::persistence_provider_name(hw));
    } else {
        // A previously-matched provider since uninstalled: restore the
        // type-derived strategy. No-op when the flag was never set.
        get_printer_state().clear_z_offset_external_persistence();
    }

    const auto mcus = hw.mcus();
    if (!mcus.empty()) {
        spdlog::info("[Moonraker Client] Subscribing to {} MCU object(s): {}", mcus.size(),
                     json(mcus).dump());
    }

    spdlog::info("[Moonraker Client] Subscribing to {} fans: {}", hw.fans().size(),
                 json(hw.fans()).dump());
    if (hw.has_fan_feedback()) {
        spdlog::debug("[MoonrakerDiscoverySequence] Subscribing to fan_feedback for RPM data");
    }
    {
        const json filament_objects = AmsBackend::required_status_objects(hw);
        if (!filament_objects.empty()) {
            std::vector<std::string> names;
            for (auto it = filament_objects.begin(); it != filament_objects.end(); ++it) {
                names.push_back(it.key());
            }
            spdlog::info("[Moonraker Client] Subscribing to {} filament system objects ({}): {}",
                         names.size(), ams_type_to_string(hw.mmu_type()), json(names).dump());
        }
    }
    spdlog::debug("[Moonraker Client] Power-loss recovery fields: {}",
                  helix::plr_required_status_fields(hw).dump());
    if (helix::zoffset::firmware_persists_z_offset(hw)) {
        spdlog::info("[Moonraker Client] Subscribing persisted z-offset objects ({})",
                     helix::zoffset::persistence_provider_name(hw));
    }
    if (hw.has_width_sensors()) {
        spdlog::info("[Moonraker Client] Subscribing to {} width sensors",
                     hw.width_sensor_objects().size());
    }
    if (hw.has_tool_changer()) {
        spdlog::info("[Moonraker Client] Subscribing to toolchanger + {} tool objects",
                     hw.tool_names().size());
    }

    {
        // A refresh asked for meanwhile stays pending and is re-checked once this settles.
        std::lock_guard<std::mutex> lock(subscription_mutex_);
        ++subscription_epoch_;
        last_app_objects_ = subscription_objects;
        last_sent_objects_ = json();
        subscribed_ = false;
        refresh_in_flight_ = false;
    }
    send_discovery_subscribe(seq, hw, subscription_objects, current_extras());
}

void MoonrakerDiscoverySequence::send_discovery_subscribe(uint64_t seq, const PrinterDiscovery& hw,
                                                          const json& app, const json& extras) {
    json objects = merge_subscription_objects(app, extras);
    const bool carried_extras = !extras.empty();
    if (carried_extras) {
        spdlog::info("[Moonraker Client] Subscribing {} plugin object(s)", extras.size());
    }
    json subscribe_params = {{"objects", objects}};
    const size_t num_subscribed = objects.size();

    // A refused plugin object is reported by the warning below, and a refused app
    // subscription by DISCOVERY_FAILED, so neither wants the generic toast. A retry's
    // failure repeats one already reported.
    const bool silent = carried_extras || failed_passes_ > 0;
    const rpc_error_policy::CallerIntent intent{silent, /*surfaces_errors=*/!silent};

    mark_step("printer.objects.subscribe");
    client_.send_jsonrpc(
        "printer.objects.subscribe", subscribe_params,
        [this, seq, num_subscribed, hw, objects](const json& sub_response) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            {
                std::lock_guard<std::mutex> lock(subscription_mutex_);
                last_sent_objects_ = objects;
                subscribed_ = true;
            }
            finish_discovery_subscription(hw, num_subscribed, sub_response);
            drain_pending_refresh();
        },
        [this, seq, num_subscribed, hw, app, extras, carried_extras](const MoonrakerError& err) {
            if (is_stale() || !is_current_sequence(seq))
                return;
            // The socket is gone; the next connection runs discovery again.
            if (err.type == MoonrakerErrorType::CONNECTION_LOST)
                return;
            if (carried_extras) {
                spdlog::warn("[Moonraker Client] Subscription with plugin objects {} failed: {}; "
                             "subscribing the app objects alone",
                             extras.dump(), err.message);
                // A timeout says nothing about the objects, so only a refusal is remembered.
                if (!err.is_transport_loss())
                    reject_extras(extras);
                send_discovery_subscribe(seq, hw, app, json::object());
                return;
            }
            // Unanswered says nothing about the objects, and without the subscription
            // nothing on the screen is live. A refusal would only repeat, so discovery
            // completes on it with the hardware it has.
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                fail_pass(seq, fmt::format("printer.objects.subscribe: {}", err.message));
                return;
            }
            get_printer_state().print_state().mark_status_unproven();
            finish_discovery_subscription(
                hw, num_subscribed,
                json{{"error", {{"code", err.code}, {"message", err.message}}}});
        },
        0, false, intent);
}

void MoonrakerDiscoverySequence::finish_discovery_subscription(const PrinterDiscovery& hw,
                                                               size_t num_subscribed,
                                                               const json& sub_response) {
    end_pass();
    uint64_t status_generation = 0;
    if (sub_response.contains("result")) {
        spdlog::info("[Moonraker Client] Subscription complete: {} objects subscribed",
                     num_subscribed);

        // Process initial state from subscription response
        // Moonraker returns current values in result.status
        if (sub_response["result"].contains("status")) {
            const auto& status = sub_response["result"]["status"];
            spdlog::info("[Moonraker Client] Processing initial printer state from subscription");
            // Replayed at the end of discovery, after live frames that arrive meanwhile.
            status_generation = client_.note_status_snapshot_taken();

            // DEBUG: Log print_stats specifically to diagnose startup sync issues
            if (status.contains("print_stats")) {
                spdlog::info("[Moonraker Client] INITIAL print_stats: {}",
                             status["print_stats"].dump());
            } else {
                spdlog::warn("[Moonraker Client] INITIAL status has NO print_stats!");
            }

            // A previous session can leave the U1's firmware holding
            // its screws-tilt calibration state, which refuses
            // unrelated filament operations until cleared. Connect
            // time is the only moment to act - never a live poll - so
            // a calibration another client is actively driving keeps
            // its state unless its own probe step proves nothing is
            // running.
            screws_tilt::reconcile_on_connect(client_, hw, status);
            // Same shape, one interlock over: a batch feed interrupted
            // by a lost connection strands the macro's `doing`, which
            // refuses every print start until cleared. Clearing is
            // safe only when no print owns the interlock - the guard
            // lives in the reconcile itself. The lookup key is the
            // config-case object name, matching the subscription.
            const std::string batch_macro =
                hw.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH);
            if (!batch_macro.empty()) {
                // A batch this process dispatched and has not seen
                // complete owns the interlock, so the reconcile must
                // not clear it on a mid-batch reconnect. The backends
                // answer the capability question; which one runs
                // batches is vendor knowledge that stays there.
                batch_feeding::reconcile_on_connect(
                    client_, status, fmt::format("gcode_macro {}", batch_macro),
                    AmsState::instance().any_filament_batch_in_flight());
            }
        }
    } else if (sub_response.contains("error")) {
        spdlog::error("[Moonraker Client] Subscription failed: {}", sub_response["error"].dump());

        // Emit discovery failed event (subscription is part of discovery)
        client_.emit_event(moonraker_event::subscribe_failed(sub_response["error"].dump()));
    }

    // Discovery complete - pass initial status to the callback so the caller
    // can dispatch it AFTER initializing subsystems (init_fans, etc.); status
    // dispatched from here would reach fan/sensor parsers before their subjects
    // exist. Copy hardware_ under lock before invoking callback (#562, #777).
    json initial_status;
    if (sub_response.contains("result") && sub_response["result"].contains("status")) {
        initial_status = sub_response["result"]["status"];
    }
    // The objects list names the tools but not their numbers; the first status
    // does, and every consumer of the hardware takes a tool's slot from its
    // position.
    if (initial_status.contains("toolchanger")) {
        std::lock_guard<std::mutex> lock(hardware_mutex_);
        hardware_.order_tools_by_number(initial_status["toolchanger"]);
    }
    if (on_discovery_complete_) {
        PrinterDiscovery hw_snapshot;
        {
            std::lock_guard<std::mutex> lock(hardware_mutex_);
            hw_snapshot = hardware_;
        }
        on_discovery_complete_(hw_snapshot, initial_status, status_generation);
    }
    discovery_completed_.store(true);
    helix::SharedCallback<void()> cb;
    {
        std::lock_guard<std::mutex> lock(pass_mutex_);
        failed_passes_ = 0;
        cb = std::move(on_complete_discovery_);
        on_complete_discovery_ = nullptr;
        on_error_discovery_ = nullptr;
    }
    if (cb) {
        cb();
    }
}

void MoonrakerDiscoverySequence::set_extras_provider(std::function<json()> provider) {
    std::lock_guard<std::mutex> lock(extras_mutex_);
    extras_provider_ = std::move(provider);
}

json MoonrakerDiscoverySequence::current_extras() {
    std::lock_guard<std::mutex> lock(extras_mutex_);
    if (!extras_provider_)
        return json::object();
    json extras = extras_provider_();
    if (!extras.is_object() || extras.empty() ||
        (!rejected_extras_.empty() && extras.dump() == rejected_extras_))
        return json::object();
    return extras;
}

void MoonrakerDiscoverySequence::reject_extras(const json& extras) {
    std::lock_guard<std::mutex> lock(extras_mutex_);
    rejected_extras_ = extras.dump();
}

void MoonrakerDiscoverySequence::reset_subscription_state() {
    std::lock_guard<std::mutex> lock(subscription_mutex_);
    ++subscription_epoch_;
    subscribed_ = false;
    last_sent_objects_ = json();
    refresh_in_flight_ = false;
    refresh_pending_ = false;
}

void MoonrakerDiscoverySequence::drain_pending_refresh() {
    bool again = false;
    {
        std::lock_guard<std::mutex> lock(subscription_mutex_);
        // A refresh in flight drains the flag itself when it settles.
        if (refresh_pending_ && !refresh_in_flight_) {
            refresh_pending_ = false;
            again = true;
        }
    }
    if (again)
        refresh_subscription();
}

void MoonrakerDiscoverySequence::refresh_subscription() {
    json app;
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(subscription_mutex_);
        if (!subscribed_ || refresh_in_flight_) {
            refresh_pending_ = true;
            return;
        }
        refresh_in_flight_ = true;
        app = last_app_objects_;
        epoch = subscription_epoch_;
    }

    json extras = current_extras();
    json objects = merge_subscription_objects(app, extras);
    bool unchanged = false;
    {
        std::lock_guard<std::mutex> lock(subscription_mutex_);
        if (subscription_epoch_ != epoch)
            return;
        if (objects == last_sent_objects_) {
            refresh_in_flight_ = false;
            unchanged = true;
        }
    }
    if (unchanged) {
        // A refresh asked for while the extras were sampled went pending behind this one.
        drain_pending_refresh();
        return;
    }

    if (!extras.empty()) {
        spdlog::info("[Moonraker Client] Subscribing {} plugin object(s)", extras.size());
    }
    // A refresh reports its own failures in the log; no request of it is the user's.
    const rpc_error_policy::CallerIntent intent{/*silent=*/true, /*surfaces_errors=*/false};
    client_.send_jsonrpc(
        "printer.objects.subscribe", json{{"objects", objects}},
        [this, epoch, objects](const json& response) {
            {
                std::lock_guard<std::mutex> lock(subscription_mutex_);
                // Whoever moved the epoch on also reset the in-flight state.
                if (subscription_epoch_ != epoch)
                    return;
                last_sent_objects_ = objects;
                refresh_in_flight_ = false;
            }
            if (response.contains("result") && response["result"].contains("status")) {
                client_.dispatch_status_update(response["result"]["status"],
                                               /*from_cached_snapshot=*/false,
                                               /*whole_objects=*/true);
            }
            drain_pending_refresh();
        },
        [this, epoch, extras](const MoonrakerError& err) {
            {
                std::lock_guard<std::mutex> lock(subscription_mutex_);
                if (subscription_epoch_ != epoch)
                    return;
                // Whether Moonraker kept the previous subscription is unknown, so the
                // next refresh re-sends rather than comparing against it.
                last_sent_objects_ = json();
                refresh_in_flight_ = false;
                if (err.type == MoonrakerErrorType::CONNECTION_LOST) {
                    // Discovery on the next connection subscribes the current extras.
                    refresh_pending_ = false;
                    return;
                }
            }
            if (!extras.empty() && !err.is_transport_loss()) {
                spdlog::warn("[Moonraker Client] Subscription with plugin objects {} failed: {}; "
                             "subscribing the app objects alone",
                             extras.dump(), err.message);
                reject_extras(extras);
                std::lock_guard<std::mutex> lock(subscription_mutex_);
                refresh_pending_ = true;
            } else {
                spdlog::error("[Moonraker Client] Subscription refresh failed: {}", err.message);
            }
            drain_pending_refresh();
        },
        0, false, intent);
}

void MoonrakerDiscoverySequence::invoke_discovery_complete() {
    if (on_discovery_complete_) {
        PrinterDiscovery snapshot;
        {
            std::lock_guard<std::mutex> lock(hardware_mutex_);
            snapshot = hardware_;
        }
        on_discovery_complete_(snapshot, json::object(), 0);
    }
}

void MoonrakerDiscoverySequence::parse_objects(const json& objects) {
    std::vector<std::string> all_objects;
    all_objects.reserve(objects.size());
    for (const auto& obj : objects) {
        if (obj.is_string()) {
            all_objects.push_back(obj.template get<std::string>());
        }
    }

    // PrinterDiscovery classifies every name once; the buckets and the
    // subscription map are views of that classification.
    std::lock_guard<std::mutex> lock(hardware_mutex_);
    hardware_.parse_objects(objects);
    spdlog::debug("[Moonraker Client] Discovered: {} heaters, {} sensors, {} load cells, {} fans, "
                  "{} LEDs, {} steppers, {} filament sensors, {} MCUs",
                  hardware_.heaters().size(), hardware_.sensors().size(),
                  hardware_.load_cells().size(), hardware_.fans().size(), hardware_.leds().size(),
                  hardware_.steppers().size(), hardware_.filament_sensor_names().size(),
                  hardware_.mcus().size());
    hardware_.set_printer_objects(all_objects);
}

void MoonrakerDiscoverySequence::parse_bed_mesh(const json& bed_mesh) {
    // Invoke bed mesh callback for API layer
    // The API layer (MoonrakerAPI) owns the bed mesh data; Client is just the transport
    helix::SharedCallback<void(const json&)> callback_copy;
    {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        callback_copy = bed_mesh_callback_;
    }
    if (callback_copy) {
        try {
            callback_copy(bed_mesh);
        } catch (const std::exception& e) {
            spdlog::error("[Moonraker Client] Bed mesh callback threw exception: {}", e.what());
        }
    }
}

} // namespace helix
