// SPDX-License-Identifier: GPL-3.0-or-later
//
// Task 14 — SoftAP + esp_http_server captive portal (companion header:
// provisioning_esp.h). Deliberately NOT the IDF wifi_provisioning component —
// this is the minimal single-page form the design calls for.
//
// Credential hygiene (R3, absolute): the portal never writes NVS itself. The
// "/save" handler validates the form, then hands the SSID/password to the
// shared WiFiManager (Task 13) exactly the way Settings > Network does —
// WiFiManager::connect() -> WifiBackendEsp::connect_network(), the ONE NVS
// writer. The password is read off the wire, passed to that call, and never
// logged at any level (only the SSID and a bool are logged below).
//
// APSTA choice (documented per the brief): WifiBackendEsp::start() (called by
// app_net_thread_main's wifi->retry_async() BEFORE this runs) already brings
// esp_wifi up in WIFI_MODE_STA. Provisioning adds soft-AP on top via
// esp_wifi_set_mode(WIFI_MODE_APSTA) rather than stopping/restarting the
// driver — the same "STA already running, layer AP on top" shape the IDF
// wifi_provisioning softAP scheme itself uses, so a join attempt during
// provisioning goes through the exact STA runtime Settings > Network uses,
// and the AP survives a failed join so the portal can report the error and
// let the user retry (R2) without losing the phone's connection to the
// device.
//
// Threading: the DNS catch-all + AP/portal lifecycle run synchronously on the
// caller's thread (app_net_thread_main's dedicated pthread — see app_boot.cpp)
// via a bounded recv-timeout poll loop; esp_http_server owns its own request
// task internally (httpd_start), which is the standard ESP-IDF shape, not a
// raw std::thread spawn. httpd handler bodies are therefore a BG-thread
// surface: the only UI-touching work (showing/hiding the instructions modal)
// is marshalled with helix::ui::queue_update(), never touched directly.

#include "provisioning_esp.h"

#include "ui_wifi_setup_hint.h"

#include "join_confirm_policy.h"
#include "portal_common.h"
#include "portal_page.h"
#include "recovery_handoff.h"
#include "sdkconfig.h"
#include "setup_hint_policy.h"

#if CONFIG_HELIX_MOCK_PRINTER

// Mock builds have no radio / net path (see app_boot.cpp's synthetic driver) —
// provisioning must never activate. Inert stubs so the call site in
// app_boot.cpp needs no #if of its own.
namespace helix {
bool provisioning_needed() {
    return false;
}
bool provisioning_run_portal() {
    return false;
}
} // namespace helix

#else // !CONFIG_HELIX_MOCK_PRINTER

#include "ui_modal.h"

#include "config.h"
#include "core/log_redact.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "nvs.h"
#include "utils/network_validation.h"
#include "wifi_backend_esp.h"
#include "wifi_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

const char* TAG = "provisioning";

using helix::esp::handoff::kWifiKeySsid;
using helix::esp::handoff::kWifiNamespace;
using helix::esp::portal::extract_field;

constexpr int kApChannel = 1;
constexpr uint8_t kApMaxConnections = 4;
constexpr int kDnsRecvTimeoutMs = 250; // bounds how often the poll loop re-checks exit flags
// The /save handler's join poll must outlast the backend's own real assoc
// envelope (wifi_backend_esp.cpp): kAssocTimeoutUs=15s, then a bounded-backoff
// retry starting at kRetryBackoffFloorUs=2s. 15s (first attempt) + 2s
// (backoff floor) + 15s (retry attempt) = 32s worst case for the common
// slow-but-successful case; 40s leaves comfortable margin so in-window
// resolution is the normal case, not the exception (review MEDIUM-1).
// How often an unused portal asks whether to give up (setup_hint_policy.h#on_portal_cap).
// With a saved network (one Settings > Network stored while the portal was up, but that
// has not associated yet), the portal closes here so the net thread exits and the
// bounded startup wait in app_boot.cpp gets to run. With none, the portal is the only
// setup screen and stays up until it is used, its button is pressed or the station
// joins: the thread's stack and the SoftAP are then held for as long as the board
// has nothing to connect to. Sized for a human doing the whole flow by hand (find
// the SSID, switch networks, type a password), not for the happy path.
constexpr uint64_t kPortalMaxUs = 10ULL * 60 * 1'000'000; // 10 min

// ---------------------------------------------------------------------------
// Cross-thread state. Process-lifetime, deliberately never torn down — same
// "leaked on purpose" shape as app_boot.cpp's s_net_lifetime (net_hil.cpp
// precedent): this is a one-shot boot-time flow with no owning object.
// ---------------------------------------------------------------------------

std::atomic<bool> s_dismiss_requested{false};
// Set from just before the hint first shows until the portal loop exits: a hint
// closed by anything but its button comes back while this holds.
std::atomic<bool> s_portal_running{false};
std::atomic<bool> s_join_succeeded{false};

using helix::esp::portal_page::JoinPhase;
std::atomic<JoinPhase> s_connect_state{JoinPhase::Idle};
// When the page was told the join succeeded (esp_timer us; 0 = not yet).
std::atomic<uint64_t> s_connected_told_us{0};
// When the current join started (esp_timer us).
std::atomic<uint64_t> s_join_started_us{0};
// Bumped by every /save; a join result carries the number it started under, and one from an
// earlier attempt is ignored.
std::atomic<uint32_t> s_join_generation{0};
// What the page adds to "Connected" about the saved printer address. Written before the state
// becomes Connected and read only after it has, so the state's ordering covers it.
std::string s_join_warning;
// Set once the loop has queued the give-up for the current join.
std::atomic<bool> s_give_up_queued{false};

std::string s_ap_ssid;
esp_netif_t* s_ap_netif = nullptr;
httpd_handle_t s_httpd = nullptr;

// Written once by provisioning_run_portal() BEFORE start_httpd() is called,
// read-only for the rest of the portal session — see scan_networks_bounded().
// No mutex needed: the write happens-before httpd (and therefore any reader)
// exists.
std::vector<helix::esp::portal_page::Network> s_scan_results;

// Whether a phone is on the setup network, polled by the portal loop; the hint
// shows the step that follows.
std::atomic<bool> s_phone_joined{false};
// The access point's address, written before the hint is first queued.
std::string s_portal_ip;

// Touched only on the LVGL/main thread (set when the modal is shown, cleared
// when it is hidden or deleted) — every access is inside a
// helix::ui::queue_update() lambda.
lv_obj_t* s_alert_dialog = nullptr;

// ---------------------------------------------------------------------------
// NVS read-only trigger check (R1)
// ---------------------------------------------------------------------------

bool read_stored_ssid_present() {
    nvs_handle_t h;
    esp_err_t rc = nvs_open(kWifiNamespace, NVS_READONLY, &h);
    if (rc == ESP_ERR_NVS_NOT_FOUND) {
        return false; // namespace never created — never seeded, never user-set
    }
    if (rc != ESP_OK) {
        spdlog::warn("[provisioning] nvs_open('wifi', READONLY) failed: {} — treating as "
                     "no stored network",
                     esp_err_to_name(rc));
        return false;
    }
    size_t len = 0;
    esp_err_t ssid_rc = nvs_get_str(h, kWifiKeySsid, nullptr, &len);
    nvs_close(h);
    return ssid_rc == ESP_OK;
}

// ---------------------------------------------------------------------------
// UI (R1): the "Set Up WiFi" hint (helix::ui::show_wifi_setup_hint), whose code
// joins a phone to the setup network and, once one has joined, opens the setup
// page. Everything here runs on the LVGL thread, queued from the net thread.
// ---------------------------------------------------------------------------

void show_hint_now();

// The hint's closes, decided by setup_hint_policy.h.
void on_hint_closed(helix::esp::SetupHintClose how) {
    switch (helix::esp::on_setup_hint_closed(how, s_portal_running.load())) {
    case helix::esp::SetupHintAction::EndPortal:
        s_dismiss_requested.store(true);
        break;
    case helix::esp::SetupHintAction::ShowAgain:
        helix::ui::queue_update("provisioning::show_modal_again", []() { show_hint_now(); });
        break;
    case helix::esp::SetupHintAction::Nothing:
        break;
    }
}

// Every close of the hint deletes its dialog. The button and provisioning's own
// hides clear the handle first, so the delete of a dialog the handle still names
// is a close the hint cannot refuse (it ignores backdrop taps and ESC): a hot
// reload, or a sweep of the modal stack.
void on_modal_deleted(lv_event_t* e) {
    if (s_alert_dialog != static_cast<lv_obj_t*>(lv_event_get_target(e))) {
        return;
    }
    s_alert_dialog = nullptr;
    on_hint_closed(helix::esp::SetupHintClose::Dismissed);
}

// Takes the hint down without it counting as the user's close.
void drop_hint_now() {
    if (lv_obj_t* dialog = s_alert_dialog) {
        s_alert_dialog = nullptr;
        Modal::hide(dialog);
    }
}

void show_hint_now() {
    // A show queued before the portal ended, or before the Settings button asked
    // it to, runs after that; it must not build a hint over a portal that is gone.
    if (!helix::esp::hint_may_show(s_portal_running.load(), s_dismiss_requested.load())) {
        return;
    }
    drop_hint_now();
    lv_obj_t* dialog =
        helix::ui::show_wifi_setup_hint(s_ap_ssid, s_portal_ip, s_phone_joined.load(), []() {
            s_alert_dialog = nullptr;
            on_hint_closed(helix::esp::SetupHintClose::SettingsButton);
        });
    if (dialog) {
        s_alert_dialog = dialog;
        lv_obj_add_event_cb(dialog, on_modal_deleted, LV_EVENT_DELETE, nullptr);
    }
}

void show_instructions_modal() {
    helix::ui::queue_update("provisioning::show_modal", []() { show_hint_now(); });
}

void hide_instructions_modal() {
    helix::ui::queue_update("provisioning::hide_modal", []() { drop_hint_now(); });
}

// ---------------------------------------------------------------------------
// Scan (R2) — one bounded, best-effort scan kicked ONCE before the portal
// opens (populates s_scan_results, read by every subsequent request — see
// its declaration above). WiFiManager::scan_once() only returns whatever's
// already cached (it triggers a scan and returns immediately, per
// src/network/wifi_manager.cpp) so a fresh SSID list needs the callback form with
// a short bounded wait — the same shape as app_net_thread_main's own boot
// wait, not a new pattern. Doing this once per portal session (not once per
// HTTP request) matters in practice: phones fire several captive-portal
// probes back to back (Android /generate_204, Apple /hotspot-detect.html,
// the user's own browser GET), and a fresh multi-second scan on each would
// make the form feel like it hangs. Best-effort: an empty result just means
// the portal's SSID field falls back to typed entry (still works — see
// the network list).
// ---------------------------------------------------------------------------

std::vector<helix::esp::portal_page::Network>
scan_networks_bounded(std::shared_ptr<helix::WiFiManager> wifi) {
    // An all-channel scan with the SoftAP up takes about 3.2 s on the K-Touch;
    // the wait ends as soon as the results arrive.
    constexpr int kScanWaitMs = 10000;
    constexpr int kScanPollMs = 200;
    constexpr int kStopScanWaitMs = 3000;

    auto results = std::make_shared<std::vector<helix::esp::portal_page::Network>>();
    auto done = std::make_shared<std::atomic<bool>>(false);

    // start_scan()/stop_scan() create and delete an lv_timer and are therefore
    // LVGL-thread-only; we are on app_net_thread_main. Hop both.
    helix::ui::queue_update("provisioning::start_scan", [wifi, results, done]() {
        wifi->start_scan([results, done](const std::vector<WiFiNetwork>& networks) {
            results->clear();
            for (const auto& n : networks) {
                results->push_back({n.ssid, n.signal_strength, n.is_secured});
            }
            done->store(true);
        });
    });

    for (int waited = 0; waited < kScanWaitMs && !done->load(); waited += kScanPollMs) {
        vTaskDelay(pdMS_TO_TICKS(kScanPollMs));
    }
    if (!done->load()) {
        ESP_LOGW(TAG, "scan: no results within %d ms; the page offers typed entry only",
                 kScanWaitMs);
    }

    // The timeout path can expire while a scan-complete dispatch is still queued,
    // so `done` alone does not make *results safe to read. stop_scan() clears
    // scan_callback_ under callback_mutex_, and WiFiManager's queued
    // scan-complete lambda re-reads that callback before touching anything
    // (wifi_manager.cpp handle_scan_complete) — both on the LVGL thread, so once
    // stop_scan() has returned there, no later dispatch can write *results.
    // Waiting for that specific point is what makes the read below safe.
    auto stopped = std::make_shared<std::atomic<bool>>(false);
    helix::ui::queue_update("provisioning::stop_scan", [wifi, stopped]() {
        wifi->stop_scan();
        stopped->store(true);
    });

    for (int waited = 0; waited < kStopScanWaitMs && !stopped->load(); waited += kScanPollMs) {
        vTaskDelay(pdMS_TO_TICKS(kScanPollMs));
    }
    if (!stopped->load()) {
        // The UI thread never drained the stop. *results may still be written,
        // so return nothing rather than read it — the shared_ptr keeps the
        // vector alive for whatever is still holding it. The portal's SSID
        // field falls back to typed entry.
        ESP_LOGW(TAG, "scan: stop_scan did not run within %d ms — dropping results",
                 kStopScanWaitMs);
        return {};
    }
    return *results;
}

// ---------------------------------------------------------------------------
// Portal page rendering — self-contained HTML, inline CSS, no external
// assets, placeholder text only (R3: no real values baked into the page
// source; host/port pre-fill below is the RUNTIME current config value, not
// a literal in the HTML template).
// ---------------------------------------------------------------------------

std::string current_moonraker_host() {
    helix::Config* config = helix::Config::get_instance();
    return config->get<std::string>(config->df() + "moonraker_host", "");
}

int current_moonraker_port() {
    helix::Config* config = helix::Config::get_instance();
    return config->get<int>(config->df() + "moonraker_port", 7125);
}

// Hands the browser's timezone to DisplaySettingsManager, which keeps any zone
// the user already picked. Offsets beyond +-14h are not a real zone.
void adopt_reported_timezone(const std::string& body) {
    std::string tz, jan_str, jul_str;
    extract_field(body, "tz", tz);
    if (!extract_field(body, "tz_jan", jan_str) || !extract_field(body, "tz_jul", jul_str)) {
        return;
    }
    const auto jan = helix::text_io::parse_leading<int>(jan_str);
    const auto jul = helix::text_io::parse_leading<int>(jul_str);
    constexpr int kMaxOffsetMinutes = 14 * 60;
    if (!jan || !jul || std::abs(*jan) > kMaxOffsetMinutes || std::abs(*jul) > kMaxOffsetMinutes) {
        return;
    }
    helix::ui::queue_update("provisioning::timezone", [tz, jan = *jan, jul = *jul]() {
        helix::DisplaySettingsManager::instance().adopt_timezone_if_unset(tz, jan, jul);
    });
}

// ---------------------------------------------------------------------------
// httpd handlers (BG thread — esp_http_server's own worker task)
// ---------------------------------------------------------------------------

esp_err_t root_get_handler(httpd_req_t* req) {
    // Also the catch-all target for OS captive-portal probes
    // (/generate_204, /hotspot-detect.html, /ncsi.txt, ...) registered below
    // via the "/*" wildcard — every unmatched GET opens straight to the form.
    std::string saved_ssid, saved_psk;
    helix::wifi_backend_esp_read_stored_credentials(saved_ssid, saved_psk);
    std::string page = helix::esp::portal_page::render_form_page(
        s_ap_ssid, s_scan_results, current_moonraker_host(), current_moonraker_port(), saved_ssid);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page.c_str(), static_cast<ssize_t>(page.size()));
    return ESP_OK;
}

void send_json(httpd_req_t* req, const std::string& body) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, body.c_str(), static_cast<ssize_t>(body.size()));
}

// A join that did not come up. connect_network() persisted these credentials before the result
// was known, and the station keeps retrying them in memory; left alone, the next boot retries a
// known-bad password forever with no portal. The namespace goes back to what the portal session
// opened over: the saved network, or empty when there was none. The radio goes
// idle so the SoftAP stays on one channel while the user tries again. LVGL thread only: the
// callers drop the WiFi manager's pending connect first.
void fail_join() {
    helix::wifi_backend_esp_abandon_join();
    s_connect_state.store(JoinPhase::Failed);
}

// The warning for the saved Moonraker host against the station's address and netmask; "" when
// the host is a name, is on the network, or the station has no address yet.
std::string station_host_warning() {
    esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info{};
    if (!sta || esp_netif_get_ip_info(sta, &info) != ESP_OK) {
        return "";
    }
    return helix::esp::portal_page::host_subnet_warning(
        current_moonraker_host(), ntohl(info.ip.addr), ntohl(info.netmask.addr));
}

esp_err_t save_post_handler(httpd_req_t* req) {
    // A join already running, or done, is not restarted: a second tab would otherwise tear down
    // a join in progress or the portal while the first page is still being told.
    if (const JoinPhase phase = s_connect_state.load();
        phase == JoinPhase::Pending || phase == JoinPhase::Connected) {
        send_json(req, helix::esp::portal_page::state_json(phase));
        return ESP_OK;
    }
    if (req->content_len == 0 || req->content_len > 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
        return ESP_OK;
    }
    std::vector<char> buf(req->content_len + 1, 0);
    size_t received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf.data() + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
            return ESP_OK;
        }
        received += static_cast<size_t>(r);
    }
    std::string body(buf.data(), received);

    // Every answer is JSON for the page's fetch; /state carries the join's progress.
    auto respond_with_error = [&](const std::string& err) {
        send_json(req, helix::esp::portal_page::state_json(JoinPhase::Failed, err));
    };

    // The form always sends all four fields, empty or not. One that is missing or refused (too
    // long, a control character) is an error: read as empty, a refused password would join the
    // network as an open one.
    std::string ssid, password, host, port_str;
    if (!extract_field(body, "ssid", ssid) ||
        !extract_field(body, "password", password) || // NEVER logged (R3)
        !extract_field(body, "host", host) || !extract_field(body, "port", port_str)) {
        respond_with_error("A field is missing, too long or holds a control character.");
        return ESP_OK;
    }

    if (const char* why = helix::esp::portal::credentials_error(ssid, password)) {
        respond_with_error(why);
        return ESP_OK;
    }
    if (!host.empty() && !is_valid_ip_or_hostname(host)) {
        respond_with_error("Moonraker host is not a valid IP address or hostname.");
        return ESP_OK;
    }
    if (!port_str.empty() && !is_valid_port(port_str)) {
        respond_with_error("Moonraker port must be a number from 1-65535.");
        return ESP_OK;
    }

    if (host.empty() && helix::is_loopback_host(current_moonraker_host())) {
        // A saved loopback host points at this display, which runs no Moonraker.
        helix::Config* config = helix::Config::get_instance();
        config->set<std::string>(config->df() + "moonraker_host", "");
        config->save();
    }
    if (!host.empty()) {
        helix::Config* config = helix::Config::get_instance();
        config->set(config->df() + "moonraker_host", host);
        if (!port_str.empty()) {
            // is_valid_port() has already held it to 1-65535.
            config->set(config->df() + "moonraker_port",
                        helix::text_io::parse_leading<int>(port_str).value_or(7125));
        }
        config->save();
    }

    adopt_reported_timezone(body);

    spdlog::info("[provisioning] portal: attempting join to '{}' (password {})",
                 helix::redact::ssid(ssid), password.empty() ? "none" : "provided");

    const uint32_t generation = ++s_join_generation;
    helix::wifi_backend_esp_portal_join_begin(ssid, password);
    s_connected_told_us.store(0);
    s_give_up_queued.store(false);
    s_join_warning.clear();
    s_join_started_us.store(static_cast<uint64_t>(esp_timer_get_time()));
    s_connect_state.store(JoinPhase::Pending);
    auto wifi = helix::get_wifi_manager();
    // We are on an esp_http_server task; connect() deletes the auth-fail grace
    // lv_timer (wifi_manager.cpp cancel_auth_fail_grace), so it has to run on
    // the LVGL thread. The answer below does not wait for it: the join moves the
    // SoftAP's channel and can drop the phone, so the page polls /state instead.
    helix::ui::queue_update("provisioning::connect", [wifi, ssid, password, generation]() {
        wifi->connect(ssid, password, [generation](bool success, const std::string&, WiFiResult) {
            if (!helix::esp::portal_page::join_result_is_current(generation,
                                                                 s_join_generation.load())) {
                return; // a result from an attempt the portal has since abandoned
            }
            if (success) {
                s_join_warning = station_host_warning();
                s_join_succeeded.store(true);
                s_connect_state.store(JoinPhase::Connected);
            } else {
                fail_join();
            }
        });
    });
    send_json(req, helix::esp::portal_page::state_json(JoinPhase::Pending));
    return ESP_OK;
}

esp_err_t state_get_handler(httpd_req_t* req) {
    const JoinPhase phase = s_connect_state.load();
    if (phase == JoinPhase::Connected) {
        s_connected_told_us.store(static_cast<uint64_t>(esp_timer_get_time()));
    }
    send_json(req, helix::esp::portal_page::join_state_json(
                       phase, phase == JoinPhase::Connected ? s_join_warning : ""));
    return ESP_OK;
}

bool start_httpd() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.max_uri_handlers = 8;
    config.lru_purge_enable = true;
    // Default (4096) is sized for C-string handlers; render_form_page() below
    // builds several std::string temporaries per request, so
    // give the httpd task's own stack more headroom (transient — this task
    // exists only while the portal is up).
    config.stack_size = 8192;
    esp_err_t rc = httpd_start(&s_httpd, &config);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(rc));
        return false;
    }
    httpd_uri_t save_uri{};
    save_uri.uri = "/save";
    save_uri.method = HTTP_POST;
    save_uri.handler = save_post_handler;
    httpd_uri_t state_uri{};
    state_uri.uri = "/state";
    state_uri.method = HTTP_GET;
    state_uri.handler = state_get_handler;
    httpd_uri_t root_uri{};
    root_uri.uri = "/*";
    root_uri.method = HTTP_GET;
    root_uri.handler = root_get_handler;
    httpd_register_uri_handler(s_httpd, &save_uri);
    httpd_register_uri_handler(s_httpd, &state_uri);
    httpd_register_uri_handler(s_httpd, &root_uri);
    return true;
}

void stop_httpd() {
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = nullptr;
    }
}

} // namespace

namespace helix {

bool provisioning_needed() {
    bool confirmed = false;
    uint32_t boots_without_join = 0;
    wifi_backend_esp_read_join_state(confirmed, boots_without_join);
    const auto decision = helix::esp::join_confirm::decide_boot(read_stored_ssid_present(),
                                                                confirmed, boots_without_join);
    if (!confirmed && decision.boots_without_join != 0) {
        wifi_backend_esp_store_boots_without_join(decision.boots_without_join);
    }
    return decision.open_portal;
}

bool provisioning_run_portal() {
    s_dismiss_requested.store(false);
    s_join_succeeded.store(false);
    s_connect_state.store(JoinPhase::Idle);
    s_connected_told_us.store(0);
    s_portal_running.store(false);
    s_ap_ssid = helix::esp::portal::ap_ssid();

    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    // Before the access point starts, so no phone gets a lease from the old range.
    const helix::esp::portal::ApAddress where =
        helix::esp::portal::put_ap_at(s_ap_netif, helix::esp::portal::kSetupIpHostOrder);
    if (where == helix::esp::portal::ApAddress::Moved) {
        ESP_LOGI(TAG, "portal: access point %s", helix::esp::portal::ap_address_name(where));
    } else {
        ESP_LOGW(TAG, "portal: access point %s", helix::esp::portal::ap_address_name(where));
    }
    esp_err_t mode_rc = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (mode_rc != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode(APSTA) failed: %s", esp_err_to_name(mode_rc));
        return false;
    }

    wifi_config_t ap_config = {};
    size_t n = std::min(s_ap_ssid.size(), sizeof(ap_config.ap.ssid));
    std::memcpy(ap_config.ap.ssid, s_ap_ssid.data(), n);
    ap_config.ap.ssid_len = static_cast<uint8_t>(n);
    ap_config.ap.channel = kApChannel;
    ap_config.ap.max_connection = kApMaxConnections;
    ap_config.ap.authmode = WIFI_AUTH_OPEN; // R3: terminal design doc is silent on AP security;
                                            // brief's default (OPEN) applies
    esp_err_t cfg_rc = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    if (cfg_rc != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(cfg_rc));
        esp_wifi_set_mode(WIFI_MODE_STA); // don't leave an unconfigured AP up with no portal
        return false;
    }
    // Best-effort: wifi is very likely already started (STA, from the caller's
    // retry_async() immediately before this). If it genuinely isn't, this
    // brings it up now that the AP config above is in place; if it's already
    // running, esp_wifi_start() just re-applies config and returns ESP_OK.
    esp_err_t start_rc = esp_wifi_start();
    if (start_rc != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_start (AP add) returned %s — continuing",
                 esp_err_to_name(start_rc));
    }

    esp_netif_ip_info_t ip_info{};
    esp_netif_get_ip_info(s_ap_netif, &ip_info);
    char ip_str[16] = {};
    esp_ip4addr_ntoa(&ip_info.ip, ip_str, static_cast<int>(sizeof(ip_str)));

    ESP_LOGI(TAG, "portal: SoftAP '%s' up, portal at http://%s", s_ap_ssid.c_str(), ip_str);
    s_portal_ip = ip_str;
    s_phone_joined.store(false);
    s_portal_running.store(true);
    show_instructions_modal();

    auto wifi = helix::get_wifi_manager();
    s_scan_results = scan_networks_bounded(wifi);

    bool httpd_up = start_httpd();
    int dns_sock = helix::esp::portal::open_dns_socket(ip_info.ip.addr, kDnsRecvTimeoutMs);
    if (!httpd_up || dns_sock < 0) {
        ESP_LOGE(TAG, "portal: httpd or DNS failed to start — tearing down");
        if (httpd_up) {
            stop_httpd();
        }
        if (dns_sock >= 0) {
            close(dns_sock);
        }
        s_portal_running.store(false);
        hide_instructions_modal();
        esp_wifi_set_mode(WIFI_MODE_STA);
        return false;
    }

    // Authoritative on ACTUAL connection state, not just the /save handler's
    // own in-window flag (review MEDIUM-1): the handler's join poll can give
    // up and render a "timed out" page while the backend keeps associating in
    // the background (its own bounded-backoff retry, wifi_backend_esp.cpp) —
    // a slow-but-real join then lands after the handler already returned,
    // with nothing to unblock this loop. Checking wifi->is_connected()
    // directly closes that window regardless of handler timing, and also
    // covers a concurrent Settings > Network join finishing first.
    //
    // The deadline is real elapsed time rather than a per-iteration accumulator
    // because dns_pump_once() returns as soon as a query arrives, well short of
    // its kDnsRecvTimeoutMs ceiling. Counting iterations would therefore run the
    // clock fast precisely while a client is talking to the portal — the case
    // that most needs the full window.
    uint64_t portal_deadline_us = static_cast<uint64_t>(esp_timer_get_time()) + kPortalMaxUs;
    bool portal_expired = false;
    uint64_t joined_seen_us = 0;
    while (!s_dismiss_requested.load()) {
        const uint64_t now_us = static_cast<uint64_t>(esp_timer_get_time());
        const JoinPhase phase = s_connect_state.load();
        const bool station_connected = s_join_succeeded.load() || wifi->is_connected();
        if (station_connected && joined_seen_us == 0) {
            joined_seen_us = now_us;
        }
        const auto step = helix::esp::portal_page::portal_loop_step(
            phase, station_connected, now_us, joined_seen_us, s_connected_told_us.load(),
            s_join_started_us.load());
        if (step == helix::esp::portal_page::LoopStep::Close) {
            break;
        }
        if (step == helix::esp::portal_page::LoopStep::GiveUp && !s_give_up_queued.exchange(true)) {
            spdlog::warn("[provisioning] portal: join result never arrived, giving up on it");
            // On the LVGL thread: disconnect() drops the manager's pending connect, so a late
            // success cannot reach the portal after its credentials are gone.
            const uint32_t generation = s_join_generation.load();
            helix::ui::queue_update("provisioning::give_up", [wifi, generation]() {
                if (s_connect_state.load() != JoinPhase::Pending ||
                    !helix::esp::portal_page::join_result_is_current(generation,
                                                                     s_join_generation.load())) {
                    return; // the result arrived, or a newer attempt began, while this was queued
                }
                wifi->disconnect();
                ++s_join_generation;
                fail_join();
            });
        }
        if (now_us >= portal_deadline_us) {
            if (helix::esp::on_portal_cap(read_stored_ssid_present()) ==
                helix::esp::PortalCapAction::Close) {
                portal_expired = true;
                break;
            }
            portal_deadline_us += kPortalMaxUs;
        }
        wifi_sta_list_t stations{};
        const bool phone = esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num > 0;
        if (phone != s_phone_joined.load()) {
            s_phone_joined.store(phone);
            show_instructions_modal();
        }
        helix::esp::portal::dns_pump_once(dns_sock, ip_info.ip.addr);
    }
    if (portal_expired) {
        ESP_LOGI(TAG, "portal: a network is saved and the portal went unused for %llu s — closing",
                 (unsigned long long)(kPortalMaxUs / 1'000'000));
    }

    s_portal_running.store(false);
    close(dns_sock);
    stop_httpd();
    // A join still pending resolves against credentials the portal no longer guards: its result
    // is made stale, the namespace goes back to what the portal opened over, and the station
    // stops retrying the attempt.
    const bool join_pending = s_connect_state.load() == JoinPhase::Pending;
    if (join_pending) {
        ++s_join_generation;
    }
    helix::wifi_backend_esp_portal_join_end(join_pending);
    if (join_pending) {
        helix::ui::queue_update("provisioning::close_pending", [wifi]() {
            wifi->disconnect();
            helix::wifi_backend_esp_stop_join_retries();
        });
    }
    // Drop back to STA-only. STA's own config/connect state (owned by
    // WifiBackendEsp) is untouched — mode is the only thing provisioning
    // changes on top of it.
    esp_wifi_set_mode(WIFI_MODE_STA);

    bool joined = s_join_succeeded.load() || wifi->is_connected();
    // Every exit hides the hint: the Settings button closed its own dialog, but a
    // re-show already queued behind it may have built another.
    hide_instructions_modal();
    ESP_LOGI(TAG, "portal: closed (%s)", joined ? "joined" : "dismissed");
    return joined;
}

} // namespace helix

#endif // !CONFIG_HELIX_MOCK_PRINTER
