// SPDX-License-Identifier: GPL-3.0-or-later
#include "recovery_wifi.h"

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "portal_common.h"
#include "recovery_handoff.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace helix::recovery_wifi {

namespace {

const char* const kTag = "recovery_wifi";

using esp::handoff::kWifiKeyPsk;
using esp::handoff::kWifiKeySsid;
using esp::handoff::kWifiNamespace;
using esp::handoff::nvs_read_string;

constexpr EventBits_t kGotIp = BIT0;
constexpr EventBits_t kFailed = BIT1;

// The form's body: an SSID (32) and a password (64), URL-encoded at most three bytes a character.
constexpr int kMaxFormBody = 512;
constexpr int kScanMax = 16;
// How long a submitted network gets to join.
constexpr int kFormJoinTimeoutMs = 20000;
// The DNS catch-all's read timeout: how often the portal loop looks at the form and the clock.
constexpr int kDnsPollMs = 200;

EventGroupHandle_t s_events;
esp_netif_t* s_ap_netif = nullptr;
uint8_t s_last_reason = 0;

// Written by the HTTP server task, taken by run_portal().
std::mutex s_form_mutex;
bool s_form_pending = false;
std::string s_form_ssid, s_form_psk;
std::string s_last_error;
std::vector<std::string> s_scanned;

void on_event(void*, esp_event_base_t base, int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const uint8_t reason = static_cast<const wifi_event_sta_disconnected_t*>(data)->reason;
        // Our own esp_wifi_disconnect() before a join reports ASSOC_LEAVE, and may do so after
        // the join has cleared the bits: it says nothing about the network being joined.
        if (reason == WIFI_REASON_ASSOC_LEAVE)
            return;
        s_last_reason = reason;
        xEventGroupSetBits(s_events, kFailed);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_events, kGotIp);
    }
}

bool read_saved(std::string& ssid, std::string& psk) {
    nvs_handle_t h;
    if (nvs_open(kWifiNamespace, NVS_READONLY, &h) != ESP_OK)
        return false;
    const bool ok = nvs_read_string(h, kWifiKeySsid, ssid) == ESP_OK && !ssid.empty();
    if (ok)
        nvs_read_string(h, kWifiKeyPsk, psk);
    nvs_close(h);
    return ok;
}

bool write_saved(const std::string& ssid, const std::string& psk) {
    nvs_handle_t h;
    if (nvs_open(kWifiNamespace, NVS_READWRITE, &h) != ESP_OK)
        return false;
    esp_err_t err = nvs_set_str(h, kWifiKeySsid, ssid.c_str());
    if (err == ESP_OK)
        err = nvs_set_str(h, kWifiKeyPsk, psk.c_str());
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

bool join(const std::string& ssid, const std::string& psk, int timeout_ms, std::string& error) {
    if (const char* why = esp::portal::credentials_error(ssid, psk)) {
        error = why;
        return false;
    }
    wifi_config_t cfg = {};
    std::memcpy(cfg.sta.ssid, ssid.data(), ssid.size());
    std::memcpy(cfg.sta.password, psk.data(), psk.size());
    cfg.sta.threshold.authmode = psk.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WEP;
    esp_wifi_disconnect();
    xEventGroupClearBits(s_events, kGotIp | kFailed);
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK || esp_wifi_connect() != ESP_OK) {
        error = "the WiFi driver refused the network";
        return false;
    }
    const EventBits_t bits =
        xEventGroupWaitBits(s_events, kGotIp | kFailed, pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (bits & kGotIp)
        return true;
    esp_wifi_disconnect();
    if (bits & kFailed) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "could not join %s (reason %u)", ssid.c_str(),
                      static_cast<unsigned>(s_last_reason));
        error = buf;
    } else {
        error = "no answer from " + ssid;
    }
    return false;
}

std::string html_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '&':
            out += "&amp;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

std::string form_page() {
    std::lock_guard<std::mutex> lock(s_form_mutex);
    std::string page =
        "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width'>"
        "<title>HelixScreen WiFi</title></head><body style='font-family:sans-serif;max-width:28em;"
        "margin:auto;padding:1em'><h2>HelixScreen WiFi setup</h2>";
    if (!s_last_error.empty())
        page += "<p style='color:#c00'>" + html_escape(s_last_error) + "</p>";
    page += "<form method=post action=/save><p>Network<br><input name=ssid list=nets "
            "maxlength=32 required style='width:100%'><datalist id=nets>";
    for (const std::string& n : s_scanned)
        page += "<option value=\"" + html_escape(n) + "\">";
    page += "</datalist></p><p>Password<br><input name=psk type=password maxlength=64 "
            "style='width:100%'></p><p><button>Join</button></p></form></body></html>";
    return page;
}

esp_err_t on_root(httpd_req_t* req) {
    const std::string page = form_page();
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page.c_str(), static_cast<ssize_t>(page.size()));
}

esp_err_t on_save(httpd_req_t* req) {
    if (req->content_len <= 0 || req->content_len > kMaxFormBody) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
        return ESP_FAIL;
    }
    char body[kMaxFormBody + 1];
    int got = 0;
    while (got < static_cast<int>(req->content_len)) {
        const int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
            return ESP_FAIL;
        }
        got += n;
    }
    body[got] = '\0';
    const std::string fields(body, static_cast<std::size_t>(got));
    std::string s, p;
    // The form always sends both fields; one missing, cut short or holding a control character
    // is refused rather than read as empty.
    const char* why = !esp::portal::extract_field(fields, "ssid", s) ||
                              !esp::portal::extract_field(fields, "psk", p)
                          ? "The network name or password is not valid."
                          : esp::portal::credentials_error(s, p);
    if (why) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_FAIL;
    }
    {
        std::lock_guard<std::mutex> lock(s_form_mutex);
        s_form_ssid = s;
        s_form_psk = p;
        s_form_pending = true;
    }
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(
        req, "<!DOCTYPE html><html><body style='font-family:sans-serif'><p>Joining "
             "the network. Watch the printer's screen; if it shows this setup "
             "again, reload this page.</p></body></html>");
}

void scan() {
    wifi_scan_config_t cfg = {};
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK)
        return;
    uint16_t n = kScanMax;
    wifi_ap_record_t recs[kScanMax];
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK)
        return;
    std::vector<std::string> names;
    for (uint16_t i = 0; i < n; ++i) {
        std::string name(reinterpret_cast<const char*>(recs[i].ssid));
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(name);
    }
    std::lock_guard<std::mutex> lock(s_form_mutex);
    s_scanned = std::move(names);
}

} // namespace

void init() {
    s_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    // The app keeps the credentials in its own NVS keys; the driver keeps none of its own.
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, nullptr);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}

bool saved() {
    std::string ssid, psk;
    return read_saved(ssid, psk);
}

bool connect_saved(int timeout_ms, std::string& error) {
    std::string ssid, psk;
    if (!read_saved(ssid, psk)) {
        error = "no WiFi network is saved";
        return false;
    }
    return join(ssid, psk, timeout_ms, error);
}

bool run_portal(const std::function<void(const PortalStatus&)>& show, int timeout_ms,
                int saved_retry_ms) {
    const std::string ap_ssid = esp::portal::ap_ssid();
    // Before the access point starts, so no phone gets a lease from the old range.
    const esp::portal::ApAddress where =
        esp::portal::put_ap_at(s_ap_netif, esp::portal::kSetupIpHostOrder);
    if (where == esp::portal::ApAddress::Moved) {
        ESP_LOGI(kTag, "access point %s", esp::portal::ap_address_name(where));
    } else {
        ESP_LOGW(kTag, "access point %s", esp::portal::ap_address_name(where));
    }
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    scan();
    wifi_config_t ap = {};
    std::memcpy(ap.ap.ssid, ap_ssid.data(), ap_ssid.size());
    ap.ap.ssid_len = static_cast<uint8_t>(ap_ssid.size());
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_AP, &ap);

    httpd_handle_t server = nullptr;
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&server, &hcfg) == ESP_OK) {
        httpd_uri_t save = {};
        save.uri = "/save";
        save.method = HTTP_POST;
        save.handler = on_save;
        httpd_register_uri_handler(server, &save);
        // Every other GET, the phones' captive-portal probes included, gets the form.
        httpd_uri_t root = {};
        root.uri = "/*";
        root.method = HTTP_GET;
        root.handler = on_root;
        httpd_register_uri_handler(server, &root);
    } else {
        ESP_LOGE(kTag, "httpd_start failed");
    }
    esp_netif_ip_info_t ip = {};
    esp_netif_get_ip_info(s_ap_netif, &ip);
    const int dns = esp::portal::open_dns_socket(ip.ip.addr, kDnsPollMs);
    char ip_str[16] = {};
    esp_ip4addr_ntoa(&ip.ip, ip_str, static_cast<int>(sizeof(ip_str)));

    PortalStatus status{ap_ssid, std::string("http://") + ip_str, {}};
    show(status);
    const int64_t start_us = esp_timer_get_time();
    int64_t next_saved_us = start_us + static_cast<int64_t>(saved_retry_ms) * 1000;
    bool joined = false;
    while (!joined && esp_timer_get_time() - start_us < static_cast<int64_t>(timeout_ms) * 1000) {
        std::string ssid, psk;
        {
            std::lock_guard<std::mutex> lock(s_form_mutex);
            if (s_form_pending) {
                ssid = s_form_ssid;
                psk = s_form_psk;
                s_form_pending = false;
            }
        }
        if (!ssid.empty()) {
            status.error = "Joining " + ssid + "...";
            show(status);
            std::string error;
            if (join(ssid, psk, kFormJoinTimeoutMs, error)) {
                if (!write_saved(ssid, psk))
                    ESP_LOGE(kTag, "joined %s but could not save it", ssid.c_str());
                joined = true;
                break;
            }
            {
                std::lock_guard<std::mutex> lock(s_form_mutex);
                s_last_error = error;
            }
            status.error = error;
            show(status);
            continue;
        }
        // A router slower to start than the screen after a power cut comes back on its own.
        if (esp_timer_get_time() >= next_saved_us && saved()) {
            std::string error;
            joined = connect_saved(kFormJoinTimeoutMs, error);
            if (!joined)
                ESP_LOGW(kTag, "saved network: %s", error.c_str());
            next_saved_us = esp_timer_get_time() + static_cast<int64_t>(saved_retry_ms) * 1000;
            continue;
        }
        if (dns >= 0)
            esp::portal::dns_pump_once(dns, ip.ip.addr);
        else
            vTaskDelay(pdMS_TO_TICKS(kDnsPollMs));
    }
    if (dns >= 0)
        close(dns);
    if (server)
        httpd_stop(server);
    esp_wifi_set_mode(WIFI_MODE_STA);
    return joined;
}

} // namespace helix::recovery_wifi
