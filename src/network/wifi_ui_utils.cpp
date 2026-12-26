// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_ui_utils.h"

#include "core/file_io.h"
#include "core/kernel_query.h"
#include "core/log_redact.h"
#include "helix_fs.h"
#include "lvgl.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <vector>

#ifdef __APPLE__
#include "core/run_capture.h"
#endif

#if !defined(__APPLE__) && !defined(HELIX_PLATFORM_ESP32)
#include <arpa/inet.h>
#include <ifaddrs.h> // no ifaddrs on newlib (ESP-IDF)
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace helix {
namespace ui {
namespace wifi {

namespace {

namespace hfs = helix::fs;

namespace tio = helix::text_io;

// Read the first line of a small sysfs file, trimmed of trailing whitespace.
// Returns empty string if the file is missing or unreadable.
std::string read_trimmed_line(const std::string& path) {
    std::string line = tio::read_first_line(path).value_or("");
    line.erase(
        std::find_if(line.rbegin(), line.rend(), [](unsigned char ch) { return !std::isspace(ch); })
            .base(),
        line.end());
    return line;
}

// Decide whether an interface under <net_dir>/<iface> is wireless. An iface is
// wireless if it exposes a `wireless/` or `phy80211` subdirectory in sysfs.
bool sysfs_iface_is_wireless(const std::string& iface_dir) {
    if (hfs::exists(hfs::join_path(iface_dir, "wireless"))) {
        return true;
    }
    return hfs::exists(hfs::join_path(iface_dir, "phy80211"));
}

// Parse interface names out of /proc/net/wireless. The file has two header
// lines, then one line per wireless iface of the form "  wlan0: 0000 ...".
std::vector<std::string> proc_wireless_ifaces(const std::string& proc_root) {
    std::vector<std::string> result;
    tio::LineReader file(proc_root + "/net/wireless");
    if (!file) {
        return result;
    }
    std::string line;
    while (file.next(line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue; // header lines have no colon
        }
        // The iface name is the leading token before the colon, sans whitespace.
        std::string name = line.substr(0, colon);
        name.erase(0, name.find_first_not_of(" \t"));
        name.erase(name.find_last_not_of(" \t") + 1);
        if (!name.empty()) {
            result.push_back(name);
        }
    }
    return result;
}

bool iface_has_global_ipv4(const std::string& iface) {
    return !iface_global_ipv4(iface).empty();
}

} // namespace

int wifi_compute_signal_icon_state(int strength_percent, bool secured) {
    strength_percent = std::max(0, std::min(100, strength_percent));

    // Determine base state from signal strength (1-4)
    int base_state;
    if (strength_percent <= 25) {
        base_state = 1; // Weak
    } else if (strength_percent <= 50) {
        base_state = 2; // Fair
    } else if (strength_percent <= 75) {
        base_state = 3; // Good
    } else {
        base_state = 4; // Excellent
    }

    // Add 4 for secured networks (1-4 = open, 5-8 = secured)
    return secured ? base_state + 4 : base_state;
}

std::string wifi_format_band_label(uint8_t band_mask) {
    std::string label;
    auto append = [&label](const char* part) {
        if (!label.empty()) {
            label += "/";
        }
        label += part;
    };

    if (band_mask & WIFI_BAND_2_4GHZ) {
        append("2.4");
    }
    if (band_mask & WIFI_BAND_5GHZ) {
        append("5");
    }
    if (band_mask & WIFI_BAND_6GHZ) {
        append("6");
    }

    if (label.empty()) {
        return label;
    }
    return label + "G";
}

bool wifi_scan_spans_multiple_bands(const std::vector<WiFiNetwork>& networks) {
    uint8_t seen = 0;
    for (const auto& net : networks) {
        seen = static_cast<uint8_t>(seen | net.band_mask);
    }
    // More than one bit set.
    return seen != 0 && (seen & (seen - 1)) != 0;
}

JoinAction wifi_join_action(bool is_secured, bool saved) {
    if (!is_secured)
        return JoinAction::ConnectOpen;
    return saved ? JoinAction::ConnectSaved : JoinAction::AskPassword;
}

bool wifi_saved_join_needs_password(WiFiResult result) {
    return result == WiFiResult::AUTHENTICATION_FAILED || result == WiFiResult::NOT_SAVED ||
           result == WiFiResult::NOT_SUPPORTED || result == WiFiResult::TIMEOUT ||
           result == WiFiResult::CONNECTION_FAILED;
}

std::string wifi_saved_join_retry_message(WiFiResult result) {
    if (result == WiFiResult::AUTHENTICATION_FAILED) {
        return lv_tr("The saved password was not accepted. Enter the password.");
    }
    return lv_tr("Could not connect with the saved settings. Enter the password.");
}

JoinFailureHint wifi_join_failure_hint(WiFiResult result, const WiFiNetwork* network,
                                       bool radio_24ghz_only) {
    switch (result) {
    case WiFiResult::AUTHENTICATION_FAILED:
    case WiFiResult::CONNECTION_FAILED:
    case WiFiResult::TIMEOUT:
    case WiFiResult::UNKNOWN_ERROR:
        break;
    default:
        return JoinFailureHint::None;
    }
    if (network && network->wpa3_only) {
        return JoinFailureHint::Wpa3Only;
    }
    // A 2.4 GHz-only radio never sees a 5 GHz twin in its scan, so the hint
    // cannot wait for one.
    if (radio_24ghz_only) {
        return JoinFailureHint::Band24Only;
    }
    return JoinFailureHint::None;
}

JoinFailureHint wifi_join_failure_hint(WiFiResult result, const std::vector<WiFiNetwork>& scanned,
                                       const std::string& ssid, bool radio_24ghz_only) {
    const auto it = std::find_if(scanned.begin(), scanned.end(),
                                 [&ssid](const WiFiNetwork& n) { return n.ssid == ssid; });
    return wifi_join_failure_hint(result, it == scanned.end() ? nullptr : &*it, radio_24ghz_only);
}

std::string wifi_with_join_hint(const std::string& message, JoinFailureHint hint) {
    switch (hint) {
    case JoinFailureHint::Wpa3Only:
        return message + "\n" +
               lv_tr("This network allows only WPA3, which this screen may not support. "
                     "Try a network that allows WPA2.");
    case JoinFailureHint::Band24Only:
        return message + "\n" +
               lv_tr("This screen uses 2.4 GHz only. If your router steers devices to 5 GHz, "
                     "turn that off or use a 2.4 GHz network.");
    case JoinFailureHint::None:
        break;
    }
    return message;
}

std::string wifi_get_device_mac(const std::string& interface) {
#ifdef __APPLE__
    // macOS: Parse ifconfig output for ether line
    int exit_code = -1;
    const std::string result =
        helix::run_capture("ifconfig " + interface + " 2>/dev/null", exit_code);

    const std::string ether_prefix = "ether ";
    size_t ether_pos = result.find(ether_prefix);
    if (ether_pos == std::string::npos) {
        spdlog::debug("[wifi_ui] No ether address found for interface '{}'", interface);
        return "";
    }

    // Extract MAC address (format: XX:XX:XX:XX:XX:XX)
    size_t mac_start = ether_pos + ether_prefix.length();
    size_t mac_end = result.find_first_of(" \t\n", mac_start);
    if (mac_end == std::string::npos) {
        mac_end = result.length();
    }

    std::string mac = result.substr(mac_start, mac_end - mac_start);

    mac.erase(
        std::find_if(mac.rbegin(), mac.rend(), [](unsigned char ch) { return !std::isspace(ch); })
            .base(),
        mac.end());

    spdlog::debug("[wifi_ui] Found MAC address for '{}': {}", interface, helix::redact::mac(mac));
    return mac;

#else
    // Linux: Read from /sys/class/net/{interface}/address
    std::string path = "/sys/class/net/" + interface + "/address";
    auto first_line = tio::read_first_line(path);

    if (!first_line) {
        spdlog::debug("[wifi_ui] Failed to open {} (interface may not exist)", path);
        return "";
    }

    std::string mac = *first_line;

    mac.erase(
        std::find_if(mac.rbegin(), mac.rend(), [](unsigned char ch) { return !std::isspace(ch); })
            .base(),
        mac.end());

    if (mac.empty()) {
        spdlog::error("[wifi_ui] MAC address file {} is empty", path);
        return "";
    }

    spdlog::debug("[wifi_ui] Found MAC address for '{}': {}", interface, helix::redact::mac(mac));
    return mac;
#endif
}

std::string iface_global_ipv4([[maybe_unused]] const std::string& iface) {
#if defined(__APPLE__) || defined(HELIX_PLATFORM_ESP32)
    return {};
#else
    ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) != 0) {
        return {};
    }
    std::string found;
    for (auto* p = ifap; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if (!p->ifa_name || iface != p->ifa_name) {
            continue;
        }
        auto* sin = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
        const uint32_t addr = ntohl(sin->sin_addr.s_addr);
        // Skip 169.254.0.0/16 (link-local / APIPA) and 127.0.0.0/8.
        if ((addr & 0xFFFF0000u) == 0xA9FE0000u) {
            continue;
        }
        if ((addr & 0xFF000000u) == 0x7F000000u) {
            continue;
        }
        char text[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)) != nullptr) {
            found = text;
            break;
        }
    }
    freeifaddrs(ifap);
    return found;
#endif
}

OsWifiLink current_os_wifi_link() {
    static KernelQuery<OsWifiLink> query;
    return query.ask([] { return probe_os_wifi_link(); }).value_or(OsWifiLink{});
}

OsWifiLink probe_os_wifi_link(const std::string& sysfs_root, const std::string& proc_root) {
    OsWifiLink link;

    const std::string net_path = sysfs_root + "/class/net";
    if (!hfs::exists(net_path)) {
        return link;
    }

    // Names appearing in /proc/net/wireless are wireless even if their sysfs
    // node lacks the expected subdirs (some drivers/older kernels).
    std::vector<std::string> proc_names = proc_wireless_ifaces(proc_root);

    if (auto entries = hfs::list_dir(net_path)) {
        for (const auto& e : *entries) {
            const std::string& iface_dir = e.path;
            const std::string& iface = e.name;

            const bool wireless =
                sysfs_iface_is_wireless(iface_dir) ||
                std::find(proc_names.begin(), proc_names.end(), iface) != proc_names.end();
            if (!wireless) {
                continue;
            }

            // operstate "up" is the authoritative signal; carrier == "1" is a
            // fallback for drivers that leave operstate at "unknown" while the
            // physical link is genuinely associated.
            const std::string operstate = read_trimmed_line(hfs::join_path(iface_dir, "operstate"));
            const std::string carrier = read_trimmed_line(hfs::join_path(iface_dir, "carrier"));
            const bool up = (operstate == "up") || (carrier == "1");

            if (up) {
                link.has_link = true;
                link.iface = iface;
                // Live socket table only corresponds to the real root; don't probe
                // getifaddrs against a fixture tree (it would report the dev box).
                if (sysfs_root == "/sys") {
                    link.has_ip = iface_has_global_ipv4(iface);
                }
                return link; // first up wireless iface wins
            }

            // Remember a wireless iface even if down, so the caller can see one
            // exists; the first up iface above takes precedence over this.
            if (link.iface.empty()) {
                link.iface = iface;
            }
        }
    }

    return link;
}

LinkPhase link_phase(const WifiBackend::ConnectionStatus& status) {
    if (!status.connected) {
        return LinkPhase::Disconnected;
    }
    if (!status.awaiting_ipv4) {
        return LinkPhase::Online;
    }
    return status.ipv4_overdue ? LinkPhase::NoAddress : LinkPhase::GettingAddress;
}

std::string display_ssid(const std::string& ssid) {
    std::string out;
    for (const unsigned char c : ssid) {
        switch (c) {
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\033':
            out += "\\e";
            break;
        default:
            if (c < 32 || c == 127) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\x";
                out += kHex[c >> 4];
                out += kHex[c & 0xf];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out;
}

bool AddressWait::observe(const WifiBackend::ConnectionStatus& status, Clock::time_point now) {
    if (!status.connected || !status.ip_address.empty()) {
        since_.reset();
        return false;
    }
    if (!since_) {
        since_ = now;
    }
    return now - *since_ >= kNoAddressAfter;
}

std::optional<AddressWait::Clock::duration> AddressWait::remaining(Clock::time_point now) const {
    if (!since_) {
        return std::nullopt;
    }
    const auto left = *since_ + kNoAddressAfter - now;
    return left > Clock::duration::zero() ? left : Clock::duration::zero();
}

} // namespace wifi
} // namespace ui
} // namespace helix
