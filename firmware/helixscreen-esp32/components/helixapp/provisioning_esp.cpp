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
#include "ui_update_queue.h"

#include "config.h"
#include "dhcpserver/dhcpserver.h"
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
#include "log_redact.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "nvs.h"
#include "text_io.h"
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

constexpr char kWifiNvsNamespace[] = "wifi"; // Task 13's namespace — read-only here
constexpr char kWifiNvsKeySsid[] = "ssid";

// The setup access point's address, 4.3.2.1. Current Android skips its captive-portal
// check when the probe host resolves to a private address, so a phone on the default
// 192.168.4.1 never opens the page by itself.
constexpr uint32_t kSetupIpHostOrder = 0x04030201;

constexpr int kApChannel = 1;
constexpr uint8_t kApMaxConnections = 4;
constexpr int DNS_PORT = 53;
constexpr int kDnsRecvTimeoutMs = 250; // bounds how often the poll loop re-checks exit flags
// The /save handler's join poll must outlast the backend's own real assoc
// envelope (wifi_backend_esp.cpp): kAssocTimeoutUs=15s, then a bounded-backoff
// retry starting at kRetryBackoffFloorUs=2s. 15s (first attempt) + 2s
// (backoff floor) + 15s (retry attempt) = 32s worst case for the common
// slow-but-successful case; 40s leaves comfortable margin so in-window
// resolution is the normal case, not the exception (review MEDIUM-1).
constexpr int kSaveJoinTimeoutMs = 40000;
constexpr int kSavePollMs = 200;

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

enum class JoinState { PENDING, CONNECTED, FAILED };
std::atomic<JoinState> s_connect_state{JoinState::PENDING};
// Written once by the WiFiManager::connect() completion callback BEFORE
// s_connect_state flips off PENDING, read only by the /save handler AFTER it
// observes that flip — the atomic provides the happens-before edge, so this
// plain std::string has no concurrent-access race despite crossing threads.
std::string s_connect_error;

std::string s_ap_ssid;
esp_netif_t* s_ap_netif = nullptr;
httpd_handle_t s_httpd = nullptr;

// Written once by provisioning_run_portal() BEFORE start_httpd() is called,
// read-only for the rest of the portal session — see scan_networks_bounded().
// No mutex needed: the write happens-before httpd (and therefore any reader)
// exists.
std::vector<std::string> s_scan_results;

// Touched only on the LVGL/main thread (set when the modal is shown, cleared
// when it is hidden or deleted) — every access is inside a
// helix::ui::queue_update() lambda.
lv_obj_t* s_alert_dialog = nullptr;

// ---------------------------------------------------------------------------
// NVS read-only trigger check (R1)
// ---------------------------------------------------------------------------

bool read_stored_ssid_present() {
    nvs_handle_t h;
    esp_err_t rc = nvs_open(kWifiNvsNamespace, NVS_READONLY, &h);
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
    esp_err_t ssid_rc = nvs_get_str(h, kWifiNvsKeySsid, nullptr, &len);
    nvs_close(h);
    return ssid_rc == ESP_OK;
}

// Where put_ap_at() left the access point.
enum class ApAddress {
    Moved,   // At the new address, handing out leases there.
    KeptOld, // Its DHCP server would not start at the new address; back at the old one.
    NoDhcp,  // Its DHCP server would not start at either; joining phones get no lease.
};

const char* ap_address_name(ApAddress where) {
    switch (where) {
    case ApAddress::Moved:
        return "moved to the setup address";
    case ApAddress::KeptOld:
        return "kept its old address";
    case ApAddress::NoDhcp:
        return "has no DHCP server: phones get no address";
    }
    return "unknown";
}

// Puts @p ap_netif at @p ip (network order) with the DNS server offered there, and
// starts its DHCP server, trying once more if it will not start.
bool serve_dhcp_at(esp_netif_t* ap_netif, const esp_netif_ip_info_t& ip) {
    esp_netif_dhcps_stop(ap_netif);
    esp_err_t rc = esp_netif_set_ip_info(ap_netif, &ip);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "ap: set_ip_info failed: %s", esp_err_to_name(rc));
    }
    esp_netif_dns_info_t dns = {};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ip.ip.addr;
    esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer,
                           sizeof offer);
    for (int attempt = 0; attempt < 2; ++attempt) {
        rc = esp_netif_dhcps_start(ap_netif);
        if (rc == ESP_OK || rc == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            return true;
        }
        ESP_LOGW(TAG, "ap: DHCP server start failed: %s", esp_err_to_name(rc));
    }
    return false;
}

// Moves the SoftAP to @p ip_host_order (a /24 with itself as gateway) and has its DHCP server
// name that address as the DNS server, so a joining phone's lookups reach the portal's DNS. A
// DHCP server that will not restart is tried once more, then the old address goes back so a
// phone still gets a lease. Call it before the access point starts, so no phone holds a lease
// from the old range.
ApAddress put_ap_at(esp_netif_t* ap_netif, uint32_t ip_host_order) {
    if (!ap_netif) {
        return ApAddress::NoDhcp;
    }
    esp_netif_ip_info_t old_ip = {};
    esp_netif_get_ip_info(ap_netif, &old_ip);
    esp_netif_ip_info_t ip = {};
    ip.ip.addr = htonl(ip_host_order);
    ip.gw.addr = htonl(ip_host_order);
    ip.netmask.addr = htonl(0xFFFFFF00u);
    if (serve_dhcp_at(ap_netif, ip)) {
        return ApAddress::Moved;
    }
    return serve_dhcp_at(ap_netif, old_ip) ? ApAddress::KeptOld : ApAddress::NoDhcp;
}

std::string make_ap_ssid() {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "HelixScreen-%02X%02X", mac[4], mac[5]);
    return buf;
}

// ---------------------------------------------------------------------------
// UI (R1) — a plain info modal via the existing Modal system. No new XML,
// subjects, or panel: the instructions are two lines of interpolated text
// (SSID + IP), which modal_alert()'s title/message args already cover
// (same shape as show_low_ram_resonance_warning's fmt::format(lv_tr(...))
// pattern) — translated static copy, interpolated dynamic values.
// ---------------------------------------------------------------------------

void show_hint_now(std::string ssid, std::string ip);

// The hint's closes, decided by setup_hint_policy.h. On the LVGL thread.
void on_hint_closed(helix::esp::SetupHintClose how, const std::string& ssid,
                    const std::string& ip) {
    switch (helix::esp::on_setup_hint_closed(how, s_portal_running.load())) {
    case helix::esp::SetupHintAction::EndPortal:
        s_dismiss_requested.store(true);
        break;
    case helix::esp::SetupHintAction::ShowAgain:
        show_hint_now(ssid, ip);
        break;
    case helix::esp::SetupHintAction::Nothing:
        break;
    }
}

// Fires on ANY close path. A re-shown hint's dialog replaces the handle before the
// old one finishes its exit animation, so only the dialog the handle names clears it.
void on_modal_deleted(lv_event_t* e) {
    if (s_alert_dialog == static_cast<lv_obj_t*>(lv_event_get_target(e))) {
        s_alert_dialog = nullptr;
    }
}

void show_hint_now(std::string ssid, std::string ip) {
    // A show queued before the portal ended, or before the Settings button asked
    // it to, runs after that; it must not build a hint over a portal that is gone.
    if (!helix::esp::hint_may_show(s_portal_running.load(), s_dismiss_requested.load())) {
        return;
    }
    std::string title = lv_tr("Set Up WiFi");
    std::string message =
        fmt::format(lv_tr("On your phone or computer, join the WiFi network \"{}\", then "
                          "open http://{} in a browser to finish setup."),
                    ssid, ip);
    // The button carries on_ok; every other close (backdrop tap, ESC, a stack
    // sweep) reaches on_dismiss. The DELETE hook below only tracks the handle.
    helix::ui::AlertOptions options;
    options.on_dismiss = [ssid, ip]() {
        on_hint_closed(helix::esp::SetupHintClose::Dismissed, ssid, ip);
    };
    lv_obj_t* dialog = helix::ui::modal_alert(
        title.c_str(), message.c_str(), ModalSeverity::Info, lv_tr("Use Settings Instead"),
        [ssid, ip]() { on_hint_closed(helix::esp::SetupHintClose::SettingsButton, ssid, ip); },
        options);
    if (dialog) {
        s_alert_dialog = dialog;
        lv_obj_add_event_cb(dialog, on_modal_deleted, LV_EVENT_DELETE, nullptr);
    }
}

void show_instructions_modal(std::string ssid, std::string ip) {
    helix::ui::queue_update("provisioning::show_modal", [ssid, ip]() { show_hint_now(ssid, ip); });
}

void hide_instructions_modal() {
    helix::ui::queue_update("provisioning::hide_modal", []() {
        if (s_alert_dialog) {
            // The handle clears first so the hide does not read as the user's close.
            lv_obj_t* dialog = s_alert_dialog;
            s_alert_dialog = nullptr;
            Modal::hide(dialog);
        }
    });
}

// ---------------------------------------------------------------------------
// Scan (R2) — one bounded, best-effort scan kicked ONCE before the portal
// opens (populates s_scan_results, read by every subsequent request — see
// its declaration above). WiFiManager::scan_once() only returns whatever's
// already cached (it triggers a scan and returns immediately, per
// src/api/wifi_manager.cpp) so a fresh SSID list needs the callback form with
// a short bounded wait — the same shape as app_net_thread_main's own boot
// wait, not a new pattern. Doing this once per portal session (not once per
// HTTP request) matters in practice: phones fire several captive-portal
// probes back to back (Android /generate_204, Apple /hotspot-detect.html,
// the user's own browser GET), and a fresh multi-second scan on each would
// make the form feel like it hangs. Best-effort: an empty result just means
// the portal's SSID field falls back to typed entry (still works — see
// render_form_page()'s <datalist>).
// ---------------------------------------------------------------------------

std::vector<std::string> scan_networks_bounded(std::shared_ptr<helix::WiFiManager> wifi) {
    constexpr int kScanWaitMs = 3000;
    constexpr int kScanPollMs = 200;
    constexpr int kStopScanWaitMs = 3000;

    auto results = std::make_shared<std::vector<std::string>>();
    auto done = std::make_shared<std::atomic<bool>>(false);

    // start_scan()/stop_scan() create and delete an lv_timer and are therefore
    // LVGL-thread-only; we are on app_net_thread_main. Hop both.
    helix::ui::queue_update("provisioning::start_scan", [wifi, results, done]() {
        wifi->start_scan([results, done](const std::vector<WiFiNetwork>& networks) {
            results->clear();
            for (const auto& n : networks) {
                results->push_back(n.ssid);
            }
            done->store(true);
        });
    });

    for (int waited = 0; waited < kScanWaitMs && !done->load(); waited += kScanPollMs) {
        vTaskDelay(pdMS_TO_TICKS(kScanPollMs));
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

std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

std::string render_form_page(const std::string& ap_ssid, const std::vector<std::string>& scanned,
                             const std::string& error_msg, const std::string& cur_host,
                             int cur_port) {
    std::string datalist;
    for (const auto& s : scanned) {
        datalist += "<option value=\"" + html_escape(s) + "\">";
    }
    std::string error_html;
    if (!error_msg.empty()) {
        error_html = "<p class=\"err\">" + html_escape(error_msg) + "</p>";
    }

    std::string html;
    html += std::string() +
            "<!doctype html><html><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>HelixScreen Setup</title><style>"
            "body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px;"
            "color:#222}h1{font-size:1.3em}label{display:block;margin-top:14px;"
            "font-weight:bold}input{width:100%;box-sizing:border-box;padding:8px;"
            "font-size:1em;margin-top:4px}button{margin-top:20px;width:100%;padding:12px;"
            "font-size:1.05em;background:#2b7a3f;color:#fff;border:0;border-radius:4px}"
            ".err{color:#b00020;font-weight:bold}.hint{color:#666;font-size:0.85em}"
            "</style></head><body>" +
            "<h1>Set up " + html_escape(ap_ssid) + "</h1>" + error_html +
            "<form method=\"POST\" action=\"/save\">"
            "<label for=\"ssid\">WiFi network</label>"
            "<input list=\"ssids\" id=\"ssid\" name=\"ssid\" required autocomplete=\"off\">"
            "<datalist id=\"ssids\">" +
            datalist +
            "</datalist>"
            "<label for=\"password\">WiFi password</label>"
            "<input type=\"password\" id=\"password\" name=\"password\" autocomplete=\"off\">"
            "<label for=\"host\">Moonraker host (optional)</label>"
            "<input id=\"host\" name=\"host\" value=\"" +
            html_escape(cur_host) +
            "\" placeholder=\"e.g. 192.168.1.50\">"
            "<label for=\"port\">Moonraker port</label>"
            "<input id=\"port\" name=\"port\" value=\"" +
            std::to_string(cur_port) +
            "\">"
            "<p class=\"hint\">Leave host blank to keep the current setting.</p>"
            "<input type=\"hidden\" id=\"tz\" name=\"tz\">"
            "<input type=\"hidden\" id=\"tz_jan\" name=\"tz_jan\">"
            "<input type=\"hidden\" id=\"tz_jul\" name=\"tz_jul\">"
            "<button type=\"submit\">Connect</button>"
            "</form>"
            // The board has no timezone of its own; the phone's sets it. The
            // offsets (minutes east of UTC) match a zone the list does not name.
            "<script>try{var y=new Date().getFullYear(),d=document;"
            "d.getElementById('tz_jan').value=-new Date(y,0,1).getTimezoneOffset();"
            "d.getElementById('tz_jul').value=-new Date(y,6,1).getTimezoneOffset();"
            "d.getElementById('tz').value=Intl.DateTimeFormat().resolvedOptions().timeZone||'';"
            "}catch(e){}</script>"
            "</body></html>";
    return html;
}

constexpr const char kSuccessPage[] =
    "<!doctype html><html><head><meta charset=\"utf-8\"><title>Connected</title></head>"
    "<body style=\"font-family:sans-serif;text-align:center;margin-top:80px\">"
    "<h1>Connected!</h1><p>HelixScreen is joining your network. You can close this page.</p>"
    "</body></html>";

std::string url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += (in[i] == '+') ? ' ' : in[i];
    }
    return out;
}

bool extract_field(const std::string& body, const char* key, std::string& out) {
    char buf[192];
    if (httpd_query_key_value(body.c_str(), key, buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    out = url_decode(buf);
    return true;
}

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
    std::string page = render_form_page(s_ap_ssid, s_scan_results, "", current_moonraker_host(),
                                        current_moonraker_port());
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page.c_str(), static_cast<ssize_t>(page.size()));
    return ESP_OK;
}

esp_err_t save_post_handler(httpd_req_t* req) {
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

    std::string ssid, password, host, port_str;
    extract_field(body, "ssid", ssid);
    extract_field(body, "password", password); // NEVER logged (R3)
    extract_field(body, "host", host);
    extract_field(body, "port", port_str);

    auto respond_with_error = [&](const std::string& err, const std::string& host_prefill) {
        std::string page = render_form_page(s_ap_ssid, s_scan_results, err, host_prefill,
                                            current_moonraker_port());
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, page.c_str(), static_cast<ssize_t>(page.size()));
    };

    if (ssid.empty()) {
        respond_with_error("Network name is required.", current_moonraker_host());
        return ESP_OK;
    }
    if (!host.empty() && !is_valid_ip_or_hostname(host)) {
        respond_with_error("Moonraker host is not a valid IP address or hostname.", host);
        return ESP_OK;
    }
    if (!port_str.empty() && !is_valid_port(port_str)) {
        respond_with_error("Moonraker port must be a number from 1-65535.", host);
        return ESP_OK;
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

    s_connect_state.store(JoinState::PENDING);
    auto wifi = helix::get_wifi_manager();
    // We are on an esp_http_server task; connect() deletes the auth-fail grace
    // lv_timer (wifi_manager.cpp cancel_auth_fail_grace), so it has to run on
    // the LVGL thread. The poll below is unchanged — s_connect_state is already
    // PENDING, so a not-yet-drained hop just reads as "still connecting".
    helix::ui::queue_update("provisioning::connect", [wifi, ssid, password]() {
        wifi->connect(ssid, password, [](bool success, const std::string& error, WiFiResult) {
            s_connect_error = error;
            s_connect_state.store(success ? JoinState::CONNECTED : JoinState::FAILED);
        });
    });

    int waited = 0;
    while (waited < kSaveJoinTimeoutMs && s_connect_state.load() == JoinState::PENDING) {
        vTaskDelay(pdMS_TO_TICKS(kSavePollMs));
        waited += kSavePollMs;
    }

    JoinState result = s_connect_state.load();
    if (result == JoinState::CONNECTED) {
        s_join_succeeded.store(true); // unblocks provisioning_run_portal()'s poll loop -> teardown
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, kSuccessPage, HTTPD_RESP_USE_STRLEN);
    } else {
        std::string reason;
        if (result == JoinState::FAILED) {
            reason = s_connect_error;
            // Self-healing rollback (review item 2): connect_network() already
            // persisted these creds to NVS before the assoc result was known
            // (Task 13's design — the NVS write is unconditional, the join
            // attempt follows). A DEFINITIVE failure (wrong password, etc.)
            // here means bad creds are now sitting in NVS; left alone, the
            // next reboot sees a stored SSID and never re-triggers the portal,
            // silently retrying a known-bad password forever in the
            // background. The "wifi" namespace was empty before this portal
            // session wrote it, so erasing it is rolling back this session's
            // own unverified write, not destroying prior user data. A bare
            // timeout (PENDING, not FAILED) is NOT rolled back — the backend
            // may still resolve it on a later background retry, which the
            // outer teardown loop's wifi->is_connected() check already
            // catches correctly.
            helix::wifi_backend_esp_clear_stored_credentials();
        } else {
            reason = "Timed out waiting for a connection.";
        }
        respond_with_error("Could not join \"" + ssid + "\": " + reason,
                           host.empty() ? current_moonraker_host() : host);
    }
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
    httpd_uri_t root_uri{};
    root_uri.uri = "/*";
    root_uri.method = HTTP_GET;
    root_uri.handler = root_get_handler;
    httpd_register_uri_handler(s_httpd, &save_uri);
    httpd_register_uri_handler(s_httpd, &root_uri);
    return true;
}

void stop_httpd() {
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = nullptr;
    }
}

// ---------------------------------------------------------------------------
// DNS catch-all (R2) — answers every A-record query with the AP's own IP so
// any domain the phone probes lands on the portal. Trimmed single-rule
// version of ESP-IDF's captive_portal example (examples/protocols/http_server/
// captive_portal/components/dns_server, Unlicense/CC0): no rule table, no
// separate task — runs as a bounded recv-timeout poll on the caller's own
// thread so one loop (below) can watch both DNS traffic and the dismiss/join
// flags without a second thread.
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct DnsHeader {
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
};
struct DnsAnswer {
    uint16_t name_ptr;
    uint16_t type;
    uint16_t klass;
    uint32_t ttl;
    uint16_t addr_len;
    uint32_t ip_addr;
};
#pragma pack(pop)

constexpr uint16_t kDnsOpcodeMask = 0x7800;
constexpr uint16_t kDnsQrFlag = 1 << 7;
constexpr uint16_t DNS_TYPE_A = 0x0001;
constexpr uint32_t kDnsAnswerTtlSec = 300;

int open_dns_socket() {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "dns: socket() failed: errno %d", errno);
        return -1;
    }
    struct timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = kDnsRecvTimeoutMs * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(DNS_PORT);
    if (bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "dns: bind() failed: errno %d", errno);
        close(sock);
        return -1;
    }
    return sock;
}

// One recv-with-timeout cycle: replies if a query arrived, returns immediately
// (timeout) otherwise so the caller's loop can re-check exit flags.
void dns_pump_once(int sock, uint32_t ap_ip_be) {
    char rx[256];
    // IPv4 only (the socket is AF_INET/SOCK_DGRAM) — this build's lwIP config
    // doesn't compile in IPv6 support, so sockaddr_in6 is an incomplete type
    // here; sockaddr_in is the correct (and sufficient) peer-address type.
    struct sockaddr_in from {};
    socklen_t fromlen = sizeof(from);
    int len =
        recvfrom(sock, rx, sizeof(rx) - 1, 0, reinterpret_cast<struct sockaddr*>(&from), &fromlen);
    if (len <= static_cast<int>(sizeof(DnsHeader))) {
        return; // timeout, error, or too short to be a real query
    }

    auto* header = reinterpret_cast<DnsHeader*>(rx);
    if ((header->flags & htons(kDnsOpcodeMask)) != 0) {
        return; // not a standard query — ignore
    }

    uint16_t qd_count = ntohs(header->qd_count);
    if (qd_count == 0) {
        return;
    }

    // Skip past the (possibly multi-label) question name to find its end —
    // we don't need the decoded name since every query gets the same answer.
    char* q = rx + sizeof(DnsHeader);
    char* end = rx + len;
    while (q < end && *q != 0) {
        q += static_cast<unsigned char>(*q) + 1;
    }
    if (q >= end) {
        return; // malformed
    }
    q += 1 + 4; // skip the terminating zero-length label + QTYPE/QCLASS

    char reply[256];
    if (len > static_cast<int>(sizeof(reply)) ||
        static_cast<size_t>(len) + sizeof(DnsAnswer) > sizeof(reply)) {
        return; // question section too large for our fixed reply buffer — drop
    }
    std::memcpy(reply, rx, len);
    header = reinterpret_cast<DnsHeader*>(reply);
    header->flags |= htons(kDnsQrFlag);
    header->an_count = htons(1);
    header->ns_count = 0;
    header->ar_count = 0;

    auto* answer = reinterpret_cast<DnsAnswer*>(reply + len);
    answer->name_ptr = htons(static_cast<uint16_t>(0xC000 | sizeof(DnsHeader)));
    answer->type = htons(DNS_TYPE_A);
    answer->klass = htons(1); // IN
    answer->ttl = htonl(kDnsAnswerTtlSec);
    answer->addr_len = htons(static_cast<uint16_t>(sizeof(uint32_t)));
    answer->ip_addr = ap_ip_be;

    int reply_len = len + static_cast<int>(sizeof(DnsAnswer));
    sendto(sock, reply, reply_len, 0, reinterpret_cast<struct sockaddr*>(&from), fromlen);
}

} // namespace

namespace helix {

bool provisioning_needed() {
    return !read_stored_ssid_present();
}

bool provisioning_run_portal() {
    s_dismiss_requested.store(false);
    s_join_succeeded.store(false);
    s_portal_running.store(false);
    s_ap_ssid = make_ap_ssid();

    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    // Before the access point starts, so no phone gets a lease from the old range.
    const ApAddress where = put_ap_at(s_ap_netif, kSetupIpHostOrder);
    if (where == ApAddress::Moved) {
        ESP_LOGI(TAG, "portal: access point %s", ap_address_name(where));
    } else {
        ESP_LOGW(TAG, "portal: access point %s", ap_address_name(where));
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
    s_portal_running.store(true);
    show_instructions_modal(s_ap_ssid, ip_str);

    auto wifi = helix::get_wifi_manager();
    s_scan_results = scan_networks_bounded(wifi);

    bool httpd_up = start_httpd();
    int dns_sock = open_dns_socket();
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
    while (!s_dismiss_requested.load() && !s_join_succeeded.load() && !wifi->is_connected()) {
        if (static_cast<uint64_t>(esp_timer_get_time()) >= portal_deadline_us) {
            if (helix::esp::on_portal_cap(read_stored_ssid_present()) ==
                helix::esp::PortalCapAction::Close) {
                portal_expired = true;
                break;
            }
            portal_deadline_us += kPortalMaxUs;
        }
        dns_pump_once(dns_sock, ip_info.ip.addr);
    }
    if (portal_expired) {
        ESP_LOGI(TAG, "portal: a network is saved and the portal went unused for %llu s — closing",
                 (unsigned long long)(kPortalMaxUs / 1'000'000));
    }

    s_portal_running.store(false);
    close(dns_sock);
    stop_httpd();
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
