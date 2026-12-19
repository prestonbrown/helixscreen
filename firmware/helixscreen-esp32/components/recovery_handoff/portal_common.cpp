// SPDX-License-Identifier: GPL-3.0-or-later
#include "portal_common.h"

#include "dhcpserver/dhcpserver.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace helix::esp::portal {

namespace {

const char* const kTag = "portal";

// A field longer than a 64-character password, each byte percent-encoded.
constexpr std::size_t kMaxFieldEncoded = 3 * 64;

int hex_val(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::string url_decode(const char* in) {
    std::string out;
    for (std::size_t i = 0; in[i]; ++i) {
        if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            const int hi = hex_val(in[i + 1]), lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += in[i] == '+' ? ' ' : in[i];
    }
    return out;
}

bool is_hex_string(const std::string& s) {
    for (char c : s) {
        if (hex_val(c) < 0)
            return false;
    }
    return true;
}

// The DNS catch-all is a trimmed single-rule version of ESP-IDF's captive_portal example
// (examples/protocols/http_server/captive_portal/components/dns_server, Unlicense/CC0): no rule
// table and no task of its own. It runs as a bounded recv-timeout poll on the caller's thread, so
// the caller's loop watches DNS traffic and its own exit conditions without a second thread.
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

constexpr int kDnsPort = 53;
constexpr uint16_t kDnsOpcodeMask = 0x7800;
constexpr uint16_t kDnsQrFlag = 1 << 7;
constexpr uint16_t kDnsTypeA = 0x0001;
constexpr uint32_t kDnsAnswerTtlSec = 300;

} // namespace

std::string ap_ssid() {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "HelixScreen-%02X%02X", mac[4], mac[5]);
    return buf;
}

bool extract_field(const std::string& body, const char* key, std::string& out) {
    char buf[kMaxFieldEncoded + 1];
    // ESP_ERR_HTTPD_RESULT_TRUNC is a refusal too: a cut value may end mid-escape.
    if (httpd_query_key_value(body.c_str(), key, buf, sizeof(buf)) != ESP_OK)
        return false;
    std::string decoded = url_decode(buf);
    for (unsigned char c : decoded) {
        if (c < 0x20 || c == 0x7f)
            return false;
    }
    out = std::move(decoded);
    return true;
}

const char* credentials_error(const std::string& ssid, const std::string& psk) {
    if (ssid.empty() || ssid.size() > 32)
        return "The network name must be 1-32 characters.";
    const std::size_t n = psk.size();
    const bool ok =
        n == 0 || n == 5 || n == 13 || (n >= 8 && n <= 63) || (n == 64 && is_hex_string(psk));
    return ok ? nullptr
              : "The password must be 8-63 characters (WPA), 5 or 13 (WEP), or empty for an "
                "open network.";
}

namespace {

// Puts @p ap_netif at @p ip (network order) with the DNS server offered there, and
// starts its DHCP server, trying once more if it will not start.
bool serve_dhcp_at(esp_netif_obj* ap_netif, const esp_netif_ip_info_t& ip) {
    esp_netif_dhcps_stop(ap_netif);
    esp_err_t rc = esp_netif_set_ip_info(ap_netif, &ip);
    if (rc != ESP_OK) {
        ESP_LOGW(kTag, "ap: set_ip_info failed: %s", esp_err_to_name(rc));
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
        ESP_LOGW(kTag, "ap: DHCP server start failed: %s", esp_err_to_name(rc));
    }
    return false;
}

} // namespace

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

ApAddress put_ap_at(esp_netif_obj* ap_netif, std::uint32_t ip_host_order) {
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

int open_dns_socket(std::uint32_t ap_ip_be, int recv_timeout_ms) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(kTag, "dns: socket() failed: errno %d", errno);
        return -1;
    }
    struct timeval tv {};
    tv.tv_sec = recv_timeout_ms / 1000;
    tv.tv_usec = (recv_timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ap_ip_be;
    addr.sin_port = htons(kDnsPort);
    if (bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ESP_LOGE(kTag, "dns: bind() failed: errno %d", errno);
        close(sock);
        return -1;
    }
    return sock;
}

// One recv-with-timeout cycle: replies if a query arrived, returns immediately
// (timeout) otherwise so the caller's loop can re-check exit flags.
void dns_pump_once(int sock, std::uint32_t ap_ip_be) {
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
    answer->type = htons(kDnsTypeA);
    answer->klass = htons(1); // IN
    answer->ttl = htonl(kDnsAnswerTtlSec);
    answer->addr_len = htons(static_cast<uint16_t>(sizeof(uint32_t)));
    answer->ip_addr = ap_ip_be;

    int reply_len = len + static_cast<int>(sizeof(DnsAnswer));
    sendto(sock, reply, reply_len, 0, reinterpret_cast<struct sockaddr*>(&from), fromlen);
}

} // namespace helix::esp::portal
