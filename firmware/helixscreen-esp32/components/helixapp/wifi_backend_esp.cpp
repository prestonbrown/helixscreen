// SPDX-License-Identifier: GPL-3.0-or-later
//
// Task 13 — WifiBackend over esp_wifi. Implements helix::create_platform_
// wifi_backend() (declared in include/wifi_backend.h) so the shared
// WiFiManager (src/network/wifi_manager.cpp) drives the real K-Touch radio the
// same way it drives NetworkManager/wpa_supplicant on desktop: register event
// callbacks, then start_async(); scan/connect/status all go through the
// WifiBackend contract.
//
// Credential handling (R2): NVS namespace "wifi" (keys "ssid"/"psk") is the
// runtime source of truth. connect_network() is the only writer. On first
// boot (namespace has no "ssid" key at all — never seeded, never user-set),
// start() seeds ONCE from CONFIG_HELIX_HIL_WIFI_SSID/PASSWORD (git-ignored
// sdkconfig.local), matching Task 12 R2's Moonraker-host seed pattern
// exactly. The password is never logged at any level, masked or not — the
// simplest way to satisfy "PSK NEVER, not even length-masked at INFO" is to
// emit zero psk diagnostics.
//
// Hardware bring-up gating: see wifi_backend_esp.h. WiFiManager is a process
// singleton (get_wifi_manager()) shared between the boot connect path
// (app_boot.cpp's app_net_start(), Task 13 R3) and the Settings > Network UI.
// Whichever caller constructs it FIRST (in practice NetworkWidget, during the
// heavy build_shell() boot phase) must not trigger esp_wifi_init on that
// thread — hardware bring-up is deferred until app_net_start()'s dedicated
// pthread opens the gate and calls WiFiManager::retry_async(), preserving
// Task 8's THE PATTERN (>=32KB internal alloc claimed only on that pthread,
// after the boot's internal-DRAM gates clear).
//
// R4 carry-forward: an assoc-timeout esp_timer (kAssocTimeoutMs) aborts a
// stalled connect attempt (the historical ~1/20-boot 75s association stall)
// by forcing esp_wifi_disconnect(), which lands on the normal disconnected
// handler's bounded-backoff retry path — never a second, competing connect
// attempt. A second esp_timer (kRetryBackoff*) retries after each disconnect
// with exponential backoff capped at kRetryBackoffCapMs, so a never-
// associating network retries forever in the background instead of parking
// any thread.

#include "wifi_backend_esp.h"

#include "core/log_redact.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_moonraker_client.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "join_confirm_policy.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "nvs_init.h"
#include "ota_update_esp.h"
#include "ping/ping_sock.h"
#include "portal_page.h"
#include "recovery_handoff.h"
#include "sdkconfig.h"
#include "wall_clock_esp.h"
#include "wifi_ap_steering.h"
#include "wifi_backend.h"
#include "wifi_scan_scheduler.h"
#include "wifi_station_config.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using helix::esp::handoff::nvs_read_string;
constexpr const char* kNvsNamespace = helix::esp::handoff::kWifiNamespace;
constexpr const char* kNvsKeySsid = helix::esp::handoff::kWifiKeySsid;
constexpr const char* kNvsKeyPsk = helix::esp::handoff::kWifiKeyPsk;
// Beside the credentials in the same namespace: whether a join with them has worked, and how many
// boots ended without one (join_confirm_policy.h). Both die with the credentials.
constexpr const char* kNvsKeyConfirmed = "joined";
constexpr const char* kNvsKeyBootsWithoutJoin = "nojoin_boots";
// Access points steering abandoned (helix::ApAvoidRecord). A namespace of its
// own keeps "wifi" written only by the credential paths.
constexpr char kNvsApNamespace[] = "wifi_ap";
constexpr char kNvsKeyAvoid[] = "avoid";

// R4: assoc-timeout — historical flake stalled association ~75s on some
// boots. 15s comfortably bounds a stalled attempt (successful assoc is
// typically <5s) while giving weak-signal joins real room before we abort
// and retry.
constexpr uint64_t kAssocTimeoutUs = 15'000'000; // 15s

// R4: bounded backoff between reconnect attempts after a disconnect. Doubles
// from the floor up to the cap, then holds — never a permanent giving-up
// (graceful degradation keeps retrying in the background indefinitely).
constexpr uint64_t kRetryBackoffFloorUs = 2'000'000; // 2s
constexpr uint64_t kRetryBackoffCapUs = 30'000'000;  // 30s
constexpr int kRetryBackoffMaxShift = 4;             // 2s * 2^4 = 32s (clamped to cap)

// Bounds internal RAM for scan-result caching regardless of how many APs are
// in range (R constraint: "no unbounded scan-result accumulation").
constexpr uint16_t kMaxScanResults = 24;

// Disconnects tolerated from an access point steering chose before falling back
// to joining by signal. One failed association is common and not a verdict.
constexpr int kPinnedJoinAttempts = 3;

int rssi_to_percent(int8_t rssi) {
    // Common linear mapping: -100dBm floor -> 0%, -50dBm ceiling -> 100%.
    int pct = 2 * (static_cast<int>(rssi) + 100);
    return std::max(0, std::min(100, pct));
}

int channel_to_mhz(uint8_t channel) {
    if (channel == 14) {
        return 2484;
    }
    if (channel >= 1 && channel <= 13) {
        return 2407 + channel * 5;
    }
    return 0; // unknown
}

void auth_mode_to_security(wifi_auth_mode_t mode, bool& secured, std::string& type) {
    switch (mode) {
    case WIFI_AUTH_OPEN:
        secured = false;
        type = "Open";
        break;
    case WIFI_AUTH_WEP:
        secured = true;
        type = "WEP";
        break;
    case WIFI_AUTH_WPA_PSK:
        secured = true;
        type = "WPA";
        break;
    case WIFI_AUTH_WPA2_PSK:
        secured = true;
        type = "WPA2";
        break;
    case WIFI_AUTH_WPA_WPA2_PSK:
        secured = true;
        type = "WPA/WPA2";
        break;
    case WIFI_AUTH_WPA3_PSK:
        secured = true;
        type = "WPA3";
        break;
    case WIFI_AUTH_WPA2_WPA3_PSK:
        secured = true;
        type = "WPA2/WPA3";
        break;
    case WIFI_AUTH_WPA2_ENTERPRISE:
        secured = true;
        type = "WPA2-Enterprise";
        break;
    case WIFI_AUTH_OWE:
        secured = true;
        type = "OWE";
        break;
    default:
        secured = true;
        type = "Unknown";
        break;
    }
}

} // namespace

namespace helix {

// Hardware bring-up gate — see wifi_backend_esp.h. Closed by default; the
// boot net thread opens it once, right before retry_async().
static std::atomic<bool> s_hw_bringup_allowed{false};

void wifi_backend_esp_allow_hardware_bringup() {
    s_hw_bringup_allowed.store(true);
}

// Internal to this TU (not in the header) — only WifiBackendEsp::start()
// below needs it.
bool wifi_backend_esp_hw_bringup_allowed() {
    return s_hw_bringup_allowed.load();
}

// Task 14 — see wifi_backend_esp.h for the self-healing rationale. Mirrors
// nvs_write_creds()'s open/write/commit/close shape exactly, erasing instead
// of writing; kept in this TU so it stays the ONLY thing (besides
// connect_network()) that ever opens the "wifi" namespace for writing.
void wifi_backend_esp_clear_stored_credentials() {
    nvs_handle_t h;
    esp_err_t rc = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (rc != ESP_OK) {
        spdlog::warn("[WifiBackend] esp32: nvs_open('wifi') failed clearing credentials: {}",
                     esp_err_to_name(rc));
        return;
    }
    // ESP_ERR_NVS_NOT_FOUND on either key is fine (already absent) — no
    // separate check needed, nvs_commit() below is what actually matters.
    nvs_erase_key(h, kNvsKeySsid);
    nvs_erase_key(h, kNvsKeyPsk);
    nvs_erase_key(h, kNvsKeyConfirmed);
    nvs_erase_key(h, kNvsKeyBootsWithoutJoin);
    esp_err_t crc = nvs_commit(h);
    if (crc != ESP_OK) {
        spdlog::warn("[WifiBackend] esp32: nvs_commit failed clearing credentials: {}",
                     esp_err_to_name(crc));
    }
    nvs_close(h);
    spdlog::info("[WifiBackend] esp32: cleared stored WiFi credentials (provisioning rollback)");
}

void wifi_backend_esp_read_join_state(bool& confirmed, uint32_t& boots_without_join,
                                      bool* flag_readable) {
    confirmed = false;
    if (flag_readable) {
        *flag_readable = false;
    }
    boots_without_join = 0;
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t flag = 0;
    const esp_err_t frc = nvs_get_u8(h, kNvsKeyConfirmed, &flag);
    using helix::esp::join_confirm::FlagRead;
    if (frc != ESP_OK && frc != ESP_ERR_NVS_NOT_FOUND) {
        spdlog::warn("[WifiBackend] esp32: reading the joined flag failed: {}",
                     esp_err_to_name(frc));
    }
    confirmed = helix::esp::join_confirm::confirmed_from_flag_read(
        frc == ESP_OK ? FlagRead::Value
                      : (frc == ESP_ERR_NVS_NOT_FOUND ? FlagRead::NotFound : FlagRead::Error),
        flag);
    if (flag_readable) {
        *flag_readable = frc == ESP_OK || frc == ESP_ERR_NVS_NOT_FOUND;
    }
    nvs_get_u32(h, kNvsKeyBootsWithoutJoin, &boots_without_join);
    nvs_close(h);
}

void wifi_backend_esp_store_boots_without_join(uint32_t boots) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, kNvsKeyBootsWithoutJoin, boots);
    nvs_commit(h);
    nvs_close(h);
}

void wifi_backend_esp_mark_join_confirmed() {
    bool confirmed = false;
    uint32_t boots = 0;
    wifi_backend_esp_read_join_state(confirmed, boots);
    if (confirmed && boots == 0) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, kNvsKeyConfirmed, 1);
    nvs_erase_key(h, kNvsKeyBootsWithoutJoin);
    nvs_commit(h);
    nvs_close(h);
}

bool wifi_backend_esp_station_config(wifi_config_t& config, const std::string& ssid,
                                     const std::string& psk) {
    static_assert(sizeof(config.sta.ssid) == helix::esp::kWifiSsidField &&
                  sizeof(config.sta.password) == helix::esp::kWifiPasswordField);
    const bool fits =
        helix::esp::copy_wifi_field(config.sta.ssid, sizeof(config.sta.ssid), ssid) &&
        helix::esp::copy_wifi_field(config.sta.password, sizeof(config.sta.password), psk);
    config.sta.threshold.authmode = psk.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    // The driver's default fast scan joins the first AP answering for the SSID. On a multi-AP
    // network that is often a distant one, where lost packets stall the connection.
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    return fits;
}

void wifi_backend_esp_keep_driver_config_in_ram() {
    // With flash storage the driver rewrites its config and a ~700-byte last-AP record on
    // every join, filling an NVS page every couple of boots. Reclaiming a page erases a flash
    // sector, and each erase stops the flash cache while the RGB panel scans out.
    const esp_err_t rc = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (rc != ESP_OK) {
        ESP_LOGW("wifi_backend_esp", "esp_wifi_set_storage(RAM) failed: 0x%x",
                 static_cast<unsigned>(rc));
    }
}

bool wifi_backend_esp_read_stored_credentials(std::string& ssid, std::string& psk) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    const bool found = nvs_read_string(h, kNvsKeySsid, ssid) == ESP_OK && !ssid.empty();
    if (found) {
        nvs_read_string(h, kNvsKeyPsk, psk); // empty = open network
    }
    nvs_close(h);
    return found;
}

} // namespace helix

namespace {

static const char* TAG = "wifi_backend_esp";

class WifiBackendEsp;

// The backend the Moonraker client's link-drop reports reach. One station
// exists per process.
std::atomic<WifiBackendEsp*> s_steering_backend{nullptr};

// The portal's join window (wifi_backend_esp.h). Guarded by s_portal_join_mutex.
std::mutex s_portal_join_mutex;
bool s_portal_join_armed = false;
bool s_portal_join_has_credentials = false;
std::string s_portal_join_ssid;
std::string s_portal_join_psk;

// The saved network a portal session opened over, taken at its first join and put back when a
// join fails. Guarded by s_portal_join_mutex.
struct SavedNetwork {
    bool taken = false;
    bool had_network = false;
    std::string ssid;
    std::string psk;
    bool confirmed = false;
    bool flag_readable = false;
    uint32_t boots_without_join = 0;
};
SavedNetwork s_portal_saved;

void restore_saved_network(const SavedNetwork& saved) {
    nvs_handle_t h;
    esp_err_t rc = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (rc != ESP_OK) {
        spdlog::warn("[WifiBackend] esp32: nvs_open('wifi') failed restoring credentials: {}",
                     esp_err_to_name(rc));
        return;
    }
    using helix::esp::join_confirm::FlagWrite;
    bool ok = nvs_set_str(h, kNvsKeySsid, saved.ssid.c_str()) == ESP_OK &&
              nvs_set_str(h, kNvsKeyPsk, saved.psk.c_str()) == ESP_OK;
    switch (helix::esp::join_confirm::flag_write_for(saved.confirmed, saved.flag_readable)) {
    case FlagWrite::Set:
        ok = ok && nvs_set_u8(h, kNvsKeyConfirmed, 1) == ESP_OK;
        break;
    case FlagWrite::Erase:
        nvs_erase_key(h, kNvsKeyConfirmed);
        break;
    case FlagWrite::Leave:
        break;
    }
    if (saved.boots_without_join != 0) {
        ok = ok && nvs_set_u32(h, kNvsKeyBootsWithoutJoin, saved.boots_without_join) == ESP_OK;
    } else {
        nvs_erase_key(h, kNvsKeyBootsWithoutJoin);
    }
    if (!ok) {
        spdlog::warn("[WifiBackend] esp32: writing the saved WiFi network back failed; not "
                     "committing");
        nvs_close(h);
        return;
    }
    esp_err_t crc = nvs_commit(h);
    if (crc != ESP_OK) {
        spdlog::warn("[WifiBackend] esp32: nvs_commit failed restoring credentials: {}",
                     esp_err_to_name(crc));
    }
    nvs_close(h);
    spdlog::info("[WifiBackend] esp32: restored the saved WiFi network (portal join failed)");
}

class WifiBackendEsp : public WifiBackend {
  public:
    WifiBackendEsp() = default;

    ~WifiBackendEsp() override {
        WifiBackendEsp* self = this;
        s_steering_backend.compare_exchange_strong(self, nullptr);
        stop();
    }

    WiFiError start() override {
        // Serializes against a concurrent start_async() re-entry — e.g. the
        // boot net thread's explicit retry_async() landing at the same time
        // as WiFiManager's own scan-timer NOT_INITIALIZED retry (helixscreen
        // #1036 pattern) firing from the UI/main thread. Mirrors
        // WifiBackendNetworkManager::start()'s start_mutex_ (desktop).
        std::lock_guard<std::mutex> start_lock(start_mutex_);

        if (running_) {
            return WiFiErrorHelper::success();
        }
        if (!helix::wifi_backend_esp_hw_bringup_allowed()) {
            spdlog::debug("[WifiBackend] esp32: hardware bring-up deferred (gate closed) — "
                          "waiting for the boot net thread");
            return WiFiError(WiFiResult::NOT_INITIALIZED,
                             "esp32 wifi hardware bring-up deferred to boot net thread",
                             "WiFi not ready yet");
        }

        esp_err_t nvs_rc = helix::esp::start_nvs();
        if (nvs_rc != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: nvs_flash_init: {} (continuing)",
                         esp_err_to_name(nvs_rc));
        }

        esp_err_t netif_rc = esp_netif_init();
        if (netif_rc != ESP_OK && netif_rc != ESP_ERR_INVALID_STATE) {
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_netif_init: ") + esp_err_to_name(netif_rc),
                             "WiFi hardware init failed");
        }
        esp_err_t loop_rc = esp_event_loop_create_default();
        if (loop_rc != ESP_OK && loop_rc != ESP_ERR_INVALID_STATE) {
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_event_loop_create_default: ") +
                                 esp_err_to_name(loop_rc),
                             "WiFi hardware init failed");
        }
        if (!netif_) {
            netif_ = esp_netif_create_default_wifi_sta();
        }

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        esp_err_t init_rc = esp_wifi_init(&cfg);
        if (init_rc != ESP_OK && init_rc != ESP_ERR_WIFI_INIT_STATE) {
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_wifi_init: ") + esp_err_to_name(init_rc),
                             "WiFi hardware init failed");
        }
        helix::wifi_backend_esp_keep_driver_config_in_ram();

        if (!handlers_registered_) {
            ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                       &WifiBackendEsp::wifi_event_handler, this));
            ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                       &WifiBackendEsp::ip_event_handler, this));
            handlers_registered_ = true;
            s_steering_backend.store(this);
            helix::EspMoonrakerClient::set_link_drop_observer(&WifiBackendEsp::on_link_drop);
            helix::EspMoonrakerClient::set_rx_stall_observer(&WifiBackendEsp::on_rx_stall);

            helix::wall_clock_esp::start();
        }

        if (!assoc_timeout_timer_) {
            esp_timer_create_args_t assoc_args = {};
            assoc_args.callback = &WifiBackendEsp::assoc_timeout_cb;
            assoc_args.arg = this;
            assoc_args.name = "wifi_assoc_to";
            ESP_ERROR_CHECK(esp_timer_create(&assoc_args, &assoc_timeout_timer_));
        }
        if (!steer_timer_) {
            esp_timer_create_args_t steer_args = {};
            steer_args.callback = &WifiBackendEsp::steer_cb;
            steer_args.arg = this;
            steer_args.name = "wifi_steer";
            ESP_ERROR_CHECK(esp_timer_create(&steer_args, &steer_timer_));
        }
        if (!retry_timer_) {
            esp_timer_create_args_t retry_args = {};
            retry_args.callback = &WifiBackendEsp::retry_cb;
            retry_args.arg = this;
            retry_args.name = "wifi_retry";
            ESP_ERROR_CHECK(esp_timer_create(&retry_args, &retry_timer_));
        }

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

        load_or_seed_credentials();
        load_avoided_aps();
        apply_wifi_config_locked();

        esp_err_t start_rc = esp_wifi_start();
        if (start_rc != ESP_OK) {
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_wifi_start: ") + esp_err_to_name(start_rc),
                             "WiFi hardware start failed");
        }
        // Modem sleep (the driver default) holds traffic until the AP's next DTIM wake-up,
        // which on a weak link adds seconds of latency and loss, enough to stall a large
        // Moonraker reply. The panel is mains powered, so it saves nothing that matters.
        const esp_err_t ps_rc = esp_wifi_set_ps(WIFI_PS_NONE);
        if (ps_rc != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: esp_wifi_set_ps(NONE) failed: {}",
                         esp_err_to_name(ps_rc));
        }

        running_ = true;
        spdlog::info("[WifiBackend] esp32: station started (ssid configured: {})",
                     !current_ssid_.empty());
        return WiFiErrorHelper::success();
    }

    void start_async() override {
        WiFiError result = start();
        if (result.success()) {
            dispatch_event("READY");
        } else if (result.result != WiFiResult::NOT_INITIALIZED) {
            // NOT_INITIALIZED here means "gate closed" (deferred, not a real
            // failure) — no INIT_FAILED noise for that; the retry_async()
            // after the gate opens is the real attempt.
            dispatch_event("INIT_FAILED", result.technical_msg);
        }
    }

    void stop() override {
        if (assoc_timeout_timer_) {
            esp_timer_stop(assoc_timeout_timer_); // no-op if not running
        }
        if (retry_timer_) {
            esp_timer_stop(retry_timer_);
        }
        if (steer_timer_) {
            esp_timer_stop(steer_timer_);
        }
        if (!running_) {
            return;
        }
        esp_wifi_disconnect();
        esp_wifi_stop();
        running_ = false;
        {
            // The next start chooses again from its own scan.
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            pinned_bssid_.reset();
            pinned_channel_ = 0;
        }
        {
            std::lock_guard<std::mutex> lock(status_mutex_);
            cached_status_ = ConnectionStatus{};
        }
        spdlog::info("[WifiBackend] esp32: station stopped");
    }

    bool is_running() const override {
        return running_;
    }

    WiFiError trigger_scan() override {
        if (!running_) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
        user_scan_ms_.store(esp_timer_get_time() / 1000);
        wifi_scan_config_t scan_cfg = {};
        scan_cfg.show_hidden = false;
        esp_err_t rc = esp_wifi_scan_start(&scan_cfg, false); // async — SCAN_DONE event follows
        if (rc != ESP_OK) {
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_wifi_scan_start: ") + esp_err_to_name(rc),
                             "Could not start scan");
        }
        return WiFiErrorHelper::success();
    }

    WiFiError get_scan_results(std::vector<WiFiNetwork>& networks) override {
        if (!running_) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
        std::lock_guard<std::mutex> lock(networks_mutex_);
        networks = cached_networks_;
        return WiFiErrorHelper::success();
    }

    WiFiError connect_network(const std::string& ssid, const std::string& password, bool) override {
        if (!running_) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
        if (ssid.empty() || ssid.size() >= 32 || password.size() >= 64) {
            return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID/password invalid or too long",
                             "Invalid network name or password");
        }

        {
            std::lock_guard<std::mutex> lock(s_portal_join_mutex);
            if (!helix::esp::portal_page::join_request_allowed(
                    s_portal_join_armed, s_portal_join_has_credentials, s_portal_join_ssid,
                    s_portal_join_psk, ssid, password)) {
                spdlog::info(
                    "[WifiBackend] esp32: connect to '{}' refused: the portal abandoned it",
                    helix::redact::ssid(ssid));
                return WiFiError(WiFiResult::BACKEND_ERROR, "join abandoned", "Join abandoned");
            }
        }

        spdlog::info("[WifiBackend] esp32: connecting to '{}'", helix::redact::ssid(ssid));

        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            current_ssid_ = ssid;
            current_psk_ = password;
            user_join_starting_.store(true);
        }
        nvs_write_creds(ssid, password); // R2: connect_network() is the only NVS writer

        // If we're mid-association, tear it down first. The resulting
        // STA_DISCONNECTED is our own noise, not a real failure.
        disconnect_for_rejoin(true);

        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            pinned_bssid_.reset();
        }
        apply_wifi_config_locked();

        retry_count_ = 0;
        explicit_connect_pending_.store(true);
        user_join_starting_.store(false);
        arm_assoc_timeout();
        esp_err_t crc = esp_wifi_connect();
        if (crc != ESP_OK && crc != ESP_ERR_WIFI_CONN) {
            explicit_connect_pending_.store(false);
            cancel_assoc_timeout();
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             std::string("esp_wifi_connect: ") + esp_err_to_name(crc),
                             "Could not start connection");
        }
        return WiFiErrorHelper::success();
    }

    WiFiError disconnect_network() override {
        if (!running_) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
        spdlog::info("[WifiBackend] esp32: disconnecting");
        cancel_assoc_timeout();
        esp_timer_stop(retry_timer_);
        esp_wifi_disconnect();
        // Not own_disconnect_pending_: a user-initiated disconnect SHOULD
        // surface as a real DISCONNECTED event (matches desktop semantics —
        // nmcli device disconnect fires the same way).
        return WiFiErrorHelper::success();
    }

    ConnectionStatus get_status() override {
        std::lock_guard<std::mutex> lock(status_mutex_);
        return cached_status_;
    }

    bool supports_5ghz() const override {
        return false; // S3 radio is 2.4GHz-only
    }

    // Forgets the network the station is trying: the in-memory config, the retry timer and
    // the association itself, so nothing keeps retrying it behind a portal that is still up.
    void abandon_join() {
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            current_ssid_.clear();
            current_psk_.clear();
            pinned_bssid_.reset();
        }
        explicit_connect_pending_.store(false);
        cancel_assoc_timeout();
        if (retry_timer_) {
            esp_timer_stop(retry_timer_);
        }
        apply_wifi_config_locked(); // the driver's copy of the network goes too
        esp_wifi_disconnect();
    }

  private:
    std::atomic<bool> running_{false};
    std::mutex start_mutex_;
    esp_netif_t* netif_ = nullptr;
    bool handlers_registered_ = false;

    std::mutex networks_mutex_;
    std::vector<WiFiNetwork> cached_networks_;

    std::mutex status_mutex_;
    ConnectionStatus cached_status_{};

    std::mutex cfg_mutex_;
    std::string current_ssid_;
    std::string current_psk_;

    // Resolves exactly one explicit connect_network() attempt with a
    // definitive CONNECTED/AUTH_FAILED — everything else (boot auto-connect,
    // background retries) reports plain DISCONNECTED so a passive observer
    // (home-panel icon) still tracks link state without spamming a "failed"
    // callback nobody is waiting on.
    std::atomic<bool> explicit_connect_pending_{false};
    // True while connect_network() sets up a join. Set under cfg_mutex_, so steering,
    // which looks again before it pins an access point, never pins one for that network.
    std::atomic<bool> user_join_starting_{false};
    // Swallows the single disconnected-event our OWN esp_wifi_disconnect()
    // (issued from connect_network() to tear down a prior session before
    // reconfiguring) produces, so it isn't misreported as a real failure of
    // the NEW attempt that follows immediately after.
    std::atomic<bool> own_disconnect_pending_{false};

    // The access point associations are held to: the one the station start
    // chose to pass over an avoided one, or the one steering moved to from a
    // stalling one; cleared by stop();
    // guarded by cfg_mutex_. After kPinnedJoinAttempts
    // unrequested disconnects in a row it is dropped and the station joins by
    // signal. That join cannot honour the avoid list: the driver can be held
    // to one BSSID but cannot exclude one, and finding another first would
    // need a scan before every rejoin. Landing back on an avoided access point
    // that still stalls starts the next run of stalled drops.
    std::optional<helix::WifiApSteering::Bssid> pinned_bssid_;
    int pinned_channel_ = 0; // where a join to pinned_bssid_ looks first; 0 = unknown
    int pinned_join_failures_ = 0;

    // Steering runs on the esp_timer task: the websocket task and the system
    // event loop that report to it have too little stack left for the logging
    // and the scan.
    esp_timer_handle_t steer_timer_ = nullptr;
    std::atomic<int64_t> pending_drop_silence_ms_{-1};
    std::atomic<bool> pending_stall_{false};
    // Replies to the router check that just ended; -1 = none to take.
    std::atomic<int> pending_router_replies_{-1};
    std::atomic<bool> router_check_running_{false};
    // The access point the router check went through. steer_cb only.
    helix::WifiApSteering::Bssid router_check_ap_{};
    // When the scan list on screen last asked for a scan; 0 = never.
    std::atomic<int64_t> user_scan_ms_{0};
    std::mutex steering_mutex_;
    helix::WifiApSteering steering_;
    std::optional<std::vector<helix::WifiApSteering::Candidate>> scanned_candidates_;

    // Station start scans the SSID before joining, so the join can pass over an
    // access point a previous run abandoned (from NVS, held in steering_) and
    // the console shows every access point it chose among. Guarded by
    // steering_mutex_ except the flag.
    std::atomic<bool> join_scan_pending_{false};
    std::optional<std::vector<helix::WifiApSteering::Candidate>> join_candidates_;
    uint8_t join_scan_ssid_[33] = {};

    std::atomic<int> retry_count_{0};
    esp_timer_handle_t assoc_timeout_timer_ = nullptr;
    esp_timer_handle_t retry_timer_ = nullptr;

    // ------------------------------------------------------------------
    // Credentials (R2)
    // ------------------------------------------------------------------

    // Populates current_ssid_/current_psk_ from NVS, seeding ONCE from
    // Kconfig if the namespace has never held a value. Never re-seeds over a
    // stored (possibly user-set) value.
    void load_or_seed_credentials() {
        nvs_handle_t h;
        if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: nvs_open('wifi') failed — no stored credentials");
            return;
        }

        std::string ssid, psk;
        esp_err_t ssid_rc = nvs_read_string(h, kNvsKeySsid, ssid);
        if (ssid_rc == ESP_ERR_NVS_NOT_FOUND) {
            // Never seeded, never user-set. Seed ONCE from Kconfig (may be
            // empty in a dev build without sdkconfig.local — that's fine,
            // just means no auto-connect target yet).
            ssid = CONFIG_HELIX_HIL_WIFI_SSID;
            psk = CONFIG_HELIX_HIL_WIFI_PASS;
            if (!ssid.empty()) {
                nvs_set_str(h, kNvsKeySsid, ssid.c_str());
                nvs_set_str(h, kNvsKeyPsk, psk.c_str());
                nvs_commit(h);
                spdlog::info("[WifiBackend] esp32: seeded first-boot WiFi SSID from Kconfig "
                             "default ('{}')",
                             helix::redact::ssid(ssid));
            } else {
                spdlog::info("[WifiBackend] esp32: no stored WiFi credentials and no Kconfig "
                             "seed — station will wait for Settings > Network");
            }
        } else if (ssid_rc == ESP_OK) {
            nvs_read_string(h, kNvsKeyPsk, psk); // best-effort; empty = open network
            spdlog::info("[WifiBackend] esp32: using stored WiFi SSID '{}' from NVS",
                         helix::redact::ssid(ssid));
        } else {
            spdlog::warn("[WifiBackend] esp32: nvs_get_str(ssid) failed: {}",
                         // PII_OK: an esp_err_t name, not the SSID itself
                         esp_err_to_name(ssid_rc));
        }
        nvs_close(h);

        std::lock_guard<std::mutex> lock(cfg_mutex_);
        current_ssid_ = ssid;
        current_psk_ = psk;
    }

    void nvs_write_creds(const std::string& ssid, const std::string& password) {
        nvs_handle_t h;
        esp_err_t rc = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
        if (rc != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: nvs_open('wifi') failed persisting credentials: {}",
                         esp_err_to_name(rc));
            return;
        }
        nvs_set_str(h, kNvsKeySsid, ssid.c_str());
        nvs_set_str(h, kNvsKeyPsk, password.c_str());
        nvs_erase_key(h, kNvsKeyConfirmed);
        nvs_erase_key(h, kNvsKeyBootsWithoutJoin);
        esp_err_t crc = nvs_commit(h);
        if (crc != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: nvs_commit failed persisting credentials: {}",
                         esp_err_to_name(crc));
        }
        nvs_close(h);
    }

    // Pushes current_ssid_/current_psk_ into the esp_wifi driver config.
    // Safe to call with an empty SSID (leaves the driver unconfigured; the
    // STA_START handler checks before auto-connecting).
    void apply_wifi_config_locked() {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        wifi_config_t wifi_config = {};
        if (!helix::wifi_backend_esp_station_config(wifi_config, current_ssid_, current_psk_)) {
            spdlog::warn("[WifiBackend] esp32: the stored SSID or password is longer than the "
                         "driver takes");
        }
        if (pinned_bssid_) {
            wifi_config.sta.bssid_set = true;
            std::memcpy(wifi_config.sta.bssid, pinned_bssid_->data(), pinned_bssid_->size());
            // One BSSID can match: a scan that starts on its channel and stops
            // there skips the all-channel sweep.
            if (pinned_channel_ > 0) {
                wifi_config.sta.channel = static_cast<uint8_t>(pinned_channel_);
                wifi_config.sta.scan_method = WIFI_FAST_SCAN;
            }
        }
        esp_err_t rc = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        if (rc != ESP_OK) {
            spdlog::warn("[WifiBackend] esp32: esp_wifi_set_config failed: {}",
                         esp_err_to_name(rc));
        }
    }

    bool has_ssid_configured() {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        return !current_ssid_.empty();
    }

    bool has_password_configured() {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        return !current_psk_.empty();
    }

    void arm_assoc_timeout() {
        if (!assoc_timeout_timer_) {
            return;
        }
        esp_timer_stop(assoc_timeout_timer_); // ignore ESP_ERR_INVALID_STATE (not running)
        esp_timer_start_once(assoc_timeout_timer_, kAssocTimeoutUs);
    }

    void cancel_assoc_timeout() {
        if (assoc_timeout_timer_) {
            esp_timer_stop(assoc_timeout_timer_);
        }
    }

    // Ends the current association ahead of our own esp_wifi_connect(). With
    // @p expect_event the one STA_DISCONNECTED this produces is swallowed: it is
    // marked before the request, since the event loop can deliver it before
    // esp_wifi_disconnect() returns. A retry left pending would arm the assoc
    // timeout against the new association.
    void disconnect_for_rejoin(bool expect_event) {
        esp_timer_stop(retry_timer_);
        if (expect_event) {
            own_disconnect_pending_.store(true);
        }
        if (esp_wifi_disconnect() != ESP_OK && expect_event) {
            own_disconnect_pending_.store(false);
        }
    }

    void schedule_retry() {
        if (!retry_timer_ || !has_ssid_configured()) {
            return;
        }
        int shift = std::min(retry_count_.load(), kRetryBackoffMaxShift);
        uint64_t backoff_us = std::min<uint64_t>(kRetryBackoffFloorUs << shift, kRetryBackoffCapUs);
        esp_timer_stop(retry_timer_);
        esp_timer_start_once(retry_timer_, backoff_us);
    }

    // WIFI_EVENT / IP_EVENT handlers run on the system event loop task — the
    // esp_wifi analogue of a background callback context (CLAUDE.md
    // threading rule). We do zero heap-heavy or teardown work here directly;
    // esp_wifi_connect()/disconnect() are lightweight driver calls (the
    // vendor's own reference pattern uses them directly from this context),
    // and dispatch_event() just invokes the registered WiFiManager callback,
    // which marshals real UI/subject work via queue_update itself.
    static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
        auto* self = static_cast<WifiBackendEsp*>(arg);
        if (!self) {
            return;
        }
        if (base != WIFI_EVENT) {
            return;
        }
        if (id == WIFI_EVENT_STA_START) {
            if (self->has_ssid_configured()) {
                self->retry_count_ = 0;
                self->arm_assoc_timeout();
                if (!self->start_join_scan()) {
                    esp_wifi_connect();
                }
            }
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            // Associated (pre-DHCP) — cancel the assoc-timeout; GOT_IP (or a
            // later disconnect) resolves the attempt from here.
            self->cancel_assoc_timeout();
            // A retry firing now would arm that timeout again and end this association.
            esp_timer_stop(self->retry_timer_);
            // A disconnect we expected and never got must not swallow the next real one.
            self->own_disconnect_pending_.store(false);
            if (data) {
                helix::WifiApSteering::Bssid bssid{};
                std::memcpy(bssid.data(), static_cast<wifi_event_sta_connected_t*>(data)->bssid,
                            bssid.size());
                std::lock_guard<std::mutex> lock(self->steering_mutex_);
                self->steering_.on_associated(bssid);
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            self->on_disconnected(data);
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            self->on_scan_done();
        }
    }

    static void ip_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
        auto* self = static_cast<WifiBackendEsp*>(arg);
        if (!self || base != IP_EVENT || id != IP_EVENT_STA_GOT_IP) {
            return;
        }
        self->on_got_ip(static_cast<ip_event_got_ip_t*>(data));
    }

    static void assoc_timeout_cb(void* arg) {
        auto* self = static_cast<WifiBackendEsp*>(arg);
        if (!self) {
            return;
        }
        if (self->join_scan_pending_.exchange(false)) {
            ESP_LOGW(TAG, "join scan did not finish; joining by signal");
            esp_wifi_scan_stop();
            self->arm_assoc_timeout();
            esp_wifi_connect();
            return;
        }
        ESP_LOGW(TAG, "assoc timeout — aborting stalled attempt (retry via disconnect handler)");
        // Abort only; the resulting STA_DISCONNECTED drives the normal
        // bounded-backoff retry path below. No competing connect() call here.
        esp_wifi_disconnect();
    }

    static void retry_cb(void* arg) {
        auto* self = static_cast<WifiBackendEsp*>(arg);
        if (!self || !self->has_ssid_configured()) {
            return;
        }
        self->retry_count_++;
        self->arm_assoc_timeout();
        esp_wifi_connect();
    }

    void on_disconnected(void* event_data) {
        cancel_assoc_timeout();

        auto* info = static_cast<wifi_event_sta_disconnected_t*>(event_data);
        ESP_LOGI(TAG, "station disconnected (reason=%d)", info ? info->reason : -1);

        if (own_disconnect_pending_.exchange(false)) {
            // Our own teardown noise from connect_network()'s pre-reconnect
            // disconnect — the fresh attempt is already in flight, don't
            // report or retry against it.
            return;
        }

        {
            std::lock_guard<std::mutex> lock(status_mutex_);
            cached_status_.connected = false;
        }
        bool unpinned = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pinned_bssid_ && ++pinned_join_failures_ >= kPinnedJoinAttempts) {
                pinned_bssid_.reset();
                unpinned = true;
            }
        }
        if (unpinned) {
            spdlog::info("[WifiBackend] esp32: the chosen access point failed {} times; rejoining "
                         "by signal",
                         kPinnedJoinAttempts);
            apply_wifi_config_locked();
        }

        bool was_explicit = explicit_connect_pending_.exchange(false);
        if (was_explicit && has_password_configured()) {
            dispatch_event("AUTH_FAILED", "Connection failed");
        } else {
            dispatch_event("DISCONNECTED");
        }

        schedule_retry();
    }

    void on_got_ip(ip_event_got_ip_t* event) {
        cancel_assoc_timeout();
        explicit_connect_pending_.store(false);
        retry_count_ = 0;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            pinned_join_failures_ = 0;
        }
        helix::wifi_backend_esp_mark_join_confirmed();

        char ip_str[16] = {};
        if (event) {
            std::snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        }

        wifi_ap_record_t ap_info = {};
        esp_err_t ap_rc = esp_wifi_sta_get_ap_info(&ap_info);

        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            cached_status_.connected = true;
            cached_status_.ssid = current_ssid_;
            cached_status_.ip_address = ip_str;
            if (ap_rc == ESP_OK) {
                cached_status_.signal_strength = rssi_to_percent(ap_info.rssi);
                cached_status_.frequency_mhz = channel_to_mhz(ap_info.primary);
                char bssid_str[18];
                std::snprintf(bssid_str, sizeof(bssid_str), "%02x:%02x:%02x:%02x:%02x:%02x",
                              ap_info.bssid[0], ap_info.bssid[1], ap_info.bssid[2],
                              ap_info.bssid[3], ap_info.bssid[4], ap_info.bssid[5]);
                cached_status_.bssid = bssid_str;
            }
        }

        uint8_t mac[6] = {};
        if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
            char mac_str[18];
            std::snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
                          mac[2], mac[3], mac[4], mac[5]);
            std::lock_guard<std::mutex> lock(status_mutex_);
            cached_status_.mac_address = mac_str;
        }

        ESP_LOGI(TAG, "got ip: %s", ip_str);
        dispatch_event("CONNECTED");
    }

    // Websocket task: hands a stalled drop to steer_cb().
    static void on_link_drop(int64_t silence_ms) {
        WifiBackendEsp* self = s_steering_backend.load();
        if (!self || !self->steer_timer_ ||
            silence_ms < helix::WifiApSteering::kLinkStallSilenceMs) {
            return;
        }
        self->pending_drop_silence_ms_.store(silence_ms);
        esp_timer_start_once(self->steer_timer_, 1); // already armed: that run takes this drop
    }

    // Housekeeping or UI task: hand over at once.
    static void on_rx_stall() {
        WifiBackendEsp* self = s_steering_backend.load();
        if (!self || !self->steer_timer_) {
            return;
        }
        self->pending_stall_.store(true);
        esp_timer_start_once(self->steer_timer_, 1);
    }

    static void steer_cb(void* arg) {
        auto* self = static_cast<WifiBackendEsp*>(arg);
        const int replies = self->pending_router_replies_.exchange(-1);
        if (replies >= 0 && self->current_ap() == self->router_check_ap_) {
            self->count_stall(replies);
        }
        if (self->pending_stall_.exchange(false) && !self->start_router_check()) {
            self->count_stall(0);
        }
        const int64_t silence_ms = self->pending_drop_silence_ms_.exchange(-1);
        if (silence_ms >= 0) {
            self->count_stalled_drop(silence_ms);
        }
        std::optional<std::vector<helix::WifiApSteering::Candidate>> candidates;
        std::optional<std::vector<helix::WifiApSteering::Candidate>> join_candidates;
        {
            std::lock_guard<std::mutex> lock(self->steering_mutex_);
            candidates.swap(self->scanned_candidates_);
            join_candidates.swap(self->join_candidates_);
        }
        if (join_candidates) {
            self->join_best_of(*join_candidates);
        }
        if (candidates) {
            self->steer_to_best_of(*candidates);
        }
    }

    // Asks the router, with pings as large as the frames a poor link loses,
    // whether the path through the access point works while Moonraker is silent.
    // False when no check could start; a check already running answers for this
    // silence too.
    bool start_router_check() {
        if (router_check_running_.exchange(true)) {
            return true;
        }
        esp_netif_ip_info_t ip = {};
        esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
        cfg.count = helix::WifiApSteering::kRouterPings;
        cfg.interval_ms = 200;
        cfg.timeout_ms = 1000;
        cfg.data_size = 1400;
        // The ping task logs a failed send itself, which needs more than its default
        // stack; sends fail whenever the station is off the network.
        cfg.task_stack_size = 4096;
        esp_ping_callbacks_t cbs = {};
        cbs.on_ping_end = &WifiBackendEsp::on_router_check_end;
        esp_ping_handle_t session = nullptr;
        if (!netif_ || esp_netif_get_ip_info(netif_, &ip) != ESP_OK || ip.gw.addr == 0) {
            router_check_running_.store(false);
            return false;
        }
        ip_addr_set_ip4_u32(&cfg.target_addr, ip.gw.addr);
        if (esp_ping_new_session(&cfg, &cbs, &session) != ESP_OK) {
            ESP_LOGW(TAG, "router check not started");
            router_check_running_.store(false);
            return false;
        }
        router_check_ap_ = current_ap();
        esp_ping_start(session);
        return true;
    }

    // Ping task, whose stack is small: hand over at once.
    static void on_router_check_end(esp_ping_handle_t session, void* /*arg*/) {
        uint32_t replies = 0;
        esp_ping_get_profile(session, ESP_PING_PROF_REPLY, &replies, sizeof(replies));
        esp_ping_delete_session(session);
        WifiBackendEsp* self = s_steering_backend.load();
        if (!self) {
            return;
        }
        self->pending_router_replies_.store(static_cast<int>(replies));
        self->router_check_running_.store(false);
        esp_timer_start_once(self->steer_timer_, 1);
    }

    helix::WifiApSteering::Bssid current_ap() {
        std::lock_guard<std::mutex> lock(steering_mutex_);
        return steering_.current();
    }

    void count_stall(int router_replies) {
        int stalls = 0;
        std::string ap;
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            steering_.on_stall(esp_timer_get_time() / 1000, router_replies);
            stalls = steering_.stalls();
            ap = helix::redact::mac(helix::format_bssid(steering_.current()));
        }
        spdlog::info("[WifiBackend] esp32: Moonraker silent via {}, the router answered {} of {} "
                     "pings ({}/{} stalls)",
                     ap, router_replies, helix::WifiApSteering::kRouterPings, stalls,
                     helix::WifiApSteering::kStalls);
        scan_if_leaving();
    }

    void count_stalled_drop(int64_t silence_ms) {
        int drops = 0;
        std::string ap;
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            steering_.on_link_drop(esp_timer_get_time() / 1000, silence_ms);
            drops = steering_.stalled_drops();
            ap = helix::redact::mac(helix::format_bssid(steering_.current()));
        }
        spdlog::info("[WifiBackend] esp32: Moonraker link silent {}ms before the drop via {} "
                     "({}/{} stalled drops)",
                     silence_ms, ap, drops, helix::WifiApSteering::kLinkStallDrops);
        scan_if_leaving();
    }

    // Whether a move would cut something off: an update fetching its release, a
    // join the user asked for, or a WiFi list on screen, which scans at least
    // every kMaxIntervalMs for as long as it shows.
    bool must_stay_associated() const {
        constexpr int64_t kListGraceMs = 10'000;
        const int64_t scanned = user_scan_ms_.load();
        const bool list_open =
            scanned != 0 && esp_timer_get_time() / 1000 - scanned <
                                helix::wifi::ScanScheduler::kMaxIntervalMs + kListGraceMs;
        return list_open || user_join_starting_.load() || explicit_connect_pending_.load() ||
               ota_update_running();
    }

    void scan_if_leaving() {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        std::string ap;
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            if (steering_.decide(nullptr, must_stay_associated(), now_ms).step !=
                helix::WifiApSteering::Step::Scan) {
                return;
            }
            steering_.scan_started(now_ms);
            ap = helix::redact::mac(helix::format_bssid(steering_.current()));
        }
        wifi_scan_config_t scan_cfg = {};
        esp_err_t rc = esp_wifi_scan_start(&scan_cfg, false);
        if (rc == ESP_OK) {
            spdlog::info("[WifiBackend] esp32: scanning for another access point than {}", ap);
        } else {
            {
                std::lock_guard<std::mutex> lock(steering_mutex_);
                steering_.take_scan_request(esp_timer_get_time() / 1000);
            }
            // The next stalled drop asks again.
            spdlog::warn("[WifiBackend] esp32: scan for another access point not started: {}",
                         esp_err_to_name(rc));
        }
    }

    // System event loop task: keeps the SSID's access points for steer_cb().
    void collect_steering_candidates(const std::vector<wifi_ap_record_t>& records) {
        std::string ssid;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            ssid = current_ssid_;
        }
        std::vector<helix::WifiApSteering::Candidate> candidates;
        for (const wifi_ap_record_t& rec : records) {
            if (ssid != reinterpret_cast<const char*>(rec.ssid)) {
                continue;
            }
            helix::WifiApSteering::Candidate c;
            std::memcpy(c.bssid.data(), rec.bssid, c.bssid.size());
            c.rssi = rec.rssi;
            c.channel = rec.primary;
            candidates.push_back(c);
        }
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            scanned_candidates_ = std::move(candidates);
        }
        esp_timer_start_once(steer_timer_, 1);
    }

    void steer_to_best_of(const std::vector<helix::WifiApSteering::Candidate>& candidates) {
        helix::WifiApSteering::Decision decision;
        helix::WifiApSteering::Bssid abandoned{};
        {
            const int64_t now_ms = esp_timer_get_time() / 1000;
            std::lock_guard<std::mutex> lock(steering_mutex_);
            if (must_stay_associated()) {
                return; // the next silence asks again
            }
            abandoned = steering_.current();
            decision = steering_.decide(&candidates, false, now_ms);
            steering_.settle(decision, now_ms);
        }
        const std::string from = helix::redact::mac(helix::format_bssid(abandoned));
        if (decision.step != helix::WifiApSteering::Step::Move) {
            spdlog::info("[WifiBackend] esp32: no better access point among {} for this SSID; "
                         "staying on {}",
                         candidates.size(), from);
            return;
        }
        const helix::WifiApSteering::Candidate& pick = decision.target;
        spdlog::info("[WifiBackend] esp32: steering from {} to {} ({} dBm)", from,
                     helix::redact::mac(helix::format_bssid(pick.bssid)), pick.rssi);
        persist_abandoned_ap(abandoned);
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (must_stay_associated()) {
                return; // a join or an update began meanwhile
            }
            pinned_bssid_ = pick.bssid;
            pinned_channel_ = pick.channel;
            pinned_join_failures_ = 0;
        }
        wifi_ap_record_t ap_info = {};
        disconnect_for_rejoin(esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);
        apply_wifi_config_locked();
        retry_count_ = 0;
        arm_assoc_timeout();
        esp_wifi_connect();
    }

    // Avoid records are read and aged once per station start (the app_net
    // thread), and written when steering abandons an access point (the
    // esp_timer task). Both are rare: a flash write stalls the display's
    // scan-out.
    void load_avoided_aps() {
        nvs_handle_t h;
        if (nvs_open(kNvsApNamespace, NVS_READWRITE, &h) != ESP_OK) {
            return;
        }
        std::string text;
        std::vector<helix::ApAvoidRecord> records;
        const bool stored = nvs_read_string(h, kNvsKeyAvoid, text) == ESP_OK;
        if (stored) {
            records = helix::parse_ap_avoid_records(text);
            const std::vector<helix::ApAvoidRecord> aged = helix::age_ap_avoid_records(records);
            esp_err_t rc = aged.empty() ? nvs_erase_key(h, kNvsKeyAvoid)
                                        : nvs_set_str(h, kNvsKeyAvoid,
                                                      helix::format_ap_avoid_records(aged).c_str());
            if (rc == ESP_OK) {
                rc = nvs_commit(h);
            }
            if (rc != ESP_OK) {
                // The records still apply to this start; the next one reads them unaged.
                ESP_LOGW(TAG, "could not store the aged avoid records: 0x%x",
                         static_cast<unsigned>(rc));
            }
        }
        nvs_close(h);

        std::vector<helix::WifiApSteering::Bssid> avoided;
        for (const helix::ApAvoidRecord& r : records) {
            avoided.push_back(r.bssid);
            // The serial console only, which prints the joined BSSID itself.
            ESP_LOGI(TAG, "avoiding %s at this start (%d more)",
                     helix::format_bssid(r.bssid).c_str(), r.starts - 1);
        }
        std::lock_guard<std::mutex> lock(steering_mutex_);
        steering_.avoid_saved(avoided, esp_timer_get_time() / 1000);
    }

    void persist_abandoned_ap(const helix::WifiApSteering::Bssid& bssid) {
        nvs_handle_t h;
        esp_err_t rc = nvs_open(kNvsApNamespace, NVS_READWRITE, &h);
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "nvs_open(wifi_ap) failed: 0x%x", static_cast<unsigned>(rc));
            return;
        }
        std::string text;
        std::vector<helix::ApAvoidRecord> records;
        if (nvs_read_string(h, kNvsKeyAvoid, text) == ESP_OK) {
            records = helix::parse_ap_avoid_records(text);
        }
        records = helix::remember_avoided_ap(std::move(records), bssid);
        rc = nvs_set_str(h, kNvsKeyAvoid, helix::format_ap_avoid_records(records).c_str());
        if (rc == ESP_OK) {
            rc = nvs_commit(h);
        }
        nvs_close(h);
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "could not store %s as avoided: 0x%x", helix::format_bssid(bssid).c_str(),
                     static_cast<unsigned>(rc));
            return;
        }
        ESP_LOGI(TAG, "avoiding %s for the next %d station starts",
                 helix::format_bssid(bssid).c_str(), helix::kApAvoidStarts);
    }

    // System event loop task, at station start. false: the scan did not start
    // and the caller joins by signal.
    bool start_join_scan() {
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            std::memset(join_scan_ssid_, 0, sizeof(join_scan_ssid_));
            std::memcpy(join_scan_ssid_, current_ssid_.data(),
                        std::min(current_ssid_.size(), sizeof(join_scan_ssid_) - 1));
        }
        wifi_scan_config_t scan_cfg = {};
        scan_cfg.ssid = join_scan_ssid_;
        scan_cfg.show_hidden = false;
        join_scan_pending_.store(true);
        const esp_err_t rc = esp_wifi_scan_start(&scan_cfg, false);
        if (rc != ESP_OK) {
            join_scan_pending_.store(false);
            ESP_LOGW(TAG, "join scan not started: 0x%x; joining by signal",
                     static_cast<unsigned>(rc));
            return false;
        }
        return true;
    }

    // System event loop task: hands the join scan to steer_cb().
    void collect_join_candidates(const std::vector<wifi_ap_record_t>& records) {
        std::string ssid;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            ssid = current_ssid_;
        }
        std::vector<helix::WifiApSteering::Candidate> candidates;
        for (const wifi_ap_record_t& rec : records) {
            if (ssid != reinterpret_cast<const char*>(rec.ssid)) {
                continue;
            }
            helix::WifiApSteering::Candidate c;
            std::memcpy(c.bssid.data(), rec.bssid, c.bssid.size());
            c.rssi = rec.rssi;
            c.channel = rec.primary;
            candidates.push_back(c);
        }
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            join_candidates_ = std::move(candidates);
        }
        esp_timer_start_once(steer_timer_, 1); // already armed: that run takes these
    }

    // esp_timer task: joins the access point pick_initial() names, or by
    // signal when it names none.
    void join_best_of(const std::vector<helix::WifiApSteering::Candidate>& candidates) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        std::optional<helix::WifiApSteering::Candidate> pick;
        std::vector<bool> avoided;
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            pick = steering_.pick_initial(candidates, now_ms);
            for (const auto& c : candidates) {
                avoided.push_back(steering_.is_avoided(c.bssid, now_ms));
            }
        }
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            const bool is_avoided = avoided[i];
            const bool chosen = pick && pick->bssid == c.bssid;
            // The serial console only, which prints the joined BSSID itself.
            ESP_LOGI(TAG, "join scan: %s ch %d %d dBm%s%s", helix::format_bssid(c.bssid).c_str(),
                     c.channel, c.rssi, is_avoided ? " avoided" : "", chosen ? " <- joining" : "");
        }
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pick) {
                pinned_bssid_ = pick->bssid;
                pinned_channel_ = pick->channel;
            } else {
                pinned_bssid_.reset();
                pinned_channel_ = 0;
            }
            pinned_join_failures_ = 0;
        }
        apply_wifi_config_locked();
        if (!pick) {
            ESP_LOGI(TAG, "join scan: none of %u access points chosen; joining by signal",
                     static_cast<unsigned>(candidates.size()));
        }
        arm_assoc_timeout();
        esp_wifi_connect();
    }

    void on_scan_done() {
        uint16_t num = 0;
        esp_wifi_scan_get_ap_num(&num);
        num = std::min(num, kMaxScanResults);

        std::vector<wifi_ap_record_t> records(num);
        if (num > 0) {
            esp_wifi_scan_get_ap_records(&num, records.data());
        }

        if (join_scan_pending_.exchange(false)) {
            // Filtered to the SSID: not a list for the network settings screen.
            collect_join_candidates(records);
            return;
        }

        bool steering_scan = false;
        {
            std::lock_guard<std::mutex> lock(steering_mutex_);
            steering_scan = steering_.take_scan_request(esp_timer_get_time() / 1000);
        }
        if (steering_scan) {
            collect_steering_candidates(records);
        }

        std::vector<WiFiNetwork> networks;
        networks.reserve(num);
        for (uint16_t i = 0; i < num; ++i) {
            const wifi_ap_record_t& rec = records[i];
            std::string ssid(reinterpret_cast<const char*>(rec.ssid));
            if (ssid.empty()) {
                continue; // skip hidden networks, matches desktop backends
            }
            bool secured = false;
            std::string sec_type;
            auth_mode_to_security(rec.authmode, secured, sec_type);
            networks.emplace_back(ssid, rssi_to_percent(rec.rssi), secured, sec_type,
                                  channel_to_mhz(rec.primary));
        }

        // Deduplicate by SSID (keep strongest signal), same as desktop backends.
        if (networks.size() > 1) {
            std::unordered_map<std::string, size_t> best_by_ssid;
            for (size_t i = 0; i < networks.size(); ++i) {
                auto it = best_by_ssid.find(networks[i].ssid);
                if (it == best_by_ssid.end()) {
                    best_by_ssid[networks[i].ssid] = i;
                } else if (networks[i].signal_strength > networks[it->second].signal_strength) {
                    it->second = i;
                }
            }
            if (best_by_ssid.size() < networks.size()) {
                std::vector<WiFiNetwork> deduped;
                deduped.reserve(best_by_ssid.size());
                for (const auto& [ssid, idx] : best_by_ssid) {
                    deduped.push_back(networks[idx]);
                }
                networks = std::move(deduped);
            }
        }

        {
            std::lock_guard<std::mutex> lock(networks_mutex_);
            cached_networks_ = std::move(networks);
        }
        ESP_LOGI(TAG, "scan complete: %u networks", static_cast<unsigned>(num));
        dispatch_event("SCAN_COMPLETE");
    }
};

} // namespace

namespace helix {

void wifi_backend_esp_portal_join_begin(const std::string& ssid, const std::string& psk) {
    std::lock_guard<std::mutex> lock(s_portal_join_mutex);
    if (!s_portal_saved.taken) {
        // Before connect_network() overwrites the namespace with this attempt's credentials.
        s_portal_saved = SavedNetwork{};
        s_portal_saved.taken = true;
        s_portal_saved.had_network =
            wifi_backend_esp_read_stored_credentials(s_portal_saved.ssid, s_portal_saved.psk);
        wifi_backend_esp_read_join_state(s_portal_saved.confirmed,
                                         s_portal_saved.boots_without_join,
                                         &s_portal_saved.flag_readable);
    }
    s_portal_join_armed = true;
    s_portal_join_has_credentials = true;
    s_portal_join_ssid = ssid;
    s_portal_join_psk = psk;
}

void wifi_backend_esp_portal_join_end(bool join_pending) {
    SavedNetwork saved;
    {
        std::lock_guard<std::mutex> lock(s_portal_join_mutex);
        s_portal_join_armed = false;
        s_portal_join_has_credentials = false;
        s_portal_join_ssid.clear();
        s_portal_join_psk.clear();
        saved = s_portal_saved;
        s_portal_saved = SavedNetwork{};
    }
    using helix::esp::join_confirm::CloseAction;
    switch (
        helix::esp::join_confirm::close_action_for(join_pending, saved.taken, saved.had_network)) {
    case CloseAction::Restore:
        restore_saved_network(saved);
        break;
    case CloseAction::Erase:
        wifi_backend_esp_clear_stored_credentials();
        break;
    case CloseAction::None:
        break;
    }
}

void wifi_backend_esp_stop_join_retries() {
    if (WifiBackendEsp* backend = s_steering_backend.load()) {
        backend->abandon_join();
    }
}

void wifi_backend_esp_abandon_join() {
    SavedNetwork saved;
    {
        std::lock_guard<std::mutex> lock(s_portal_join_mutex);
        s_portal_join_has_credentials = false;
        saved = s_portal_saved;
    }
    // The station stops first: a got-IP in the gap would confirm the restored network.
    wifi_backend_esp_stop_join_retries();
    if (saved.taken && helix::esp::join_confirm::rollback_for(saved.had_network) ==
                           helix::esp::join_confirm::Rollback::Restore) {
        restore_saved_network(saved);
    } else {
        wifi_backend_esp_clear_stored_credentials();
    }
}

std::unique_ptr<WifiBackend> create_platform_wifi_backend(bool silent) {
    auto backend = std::make_unique<WifiBackendEsp>();
    backend->set_silent(silent);
    return backend;
}

} // namespace helix
