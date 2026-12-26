// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/error_reporting.h"
#include "core/log_redact.h"
#include "spdlog/spdlog.h"
#include "wifi_backend_wpa_supplicant.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string_view>

// find_network_id() is pure string parsing with no OS dependency, and its
// declaration in the header sits outside the __APPLE__ guard so it can be
// unit-tested on macOS — so its definition lives outside the guard too,
// unlike the wpa_ctrl-dependent implementation below.
namespace helix::wifi::detail {
std::string wpa_ssid_text(const std::string& ssid) {
    std::string out;
    for (const unsigned char c : ssid) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\033':
            out += "\\e";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c >= 32 && c <= 126) {
                out += static_cast<char>(c);
            } else {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\x";
                out += kHex[c >> 4];
                out += kHex[c & 0xf];
            }
        }
    }
    return out;
}

namespace {
std::string hex_bytes(const std::string& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    for (const unsigned char c : bytes) {
        hex += kHex[c >> 4];
        hex += kHex[c & 0xf];
    }
    return hex;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
} // namespace

std::string wpa_ssid_from_text(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 >= text.size()) {
            out += text[i];
            continue;
        }
        const char e = text[i + 1];
        switch (e) {
        case '\\':
        case '"':
            out += e;
            ++i;
            continue;
        case 'n':
            out += '\n';
            ++i;
            continue;
        case 'r':
            out += '\r';
            ++i;
            continue;
        case 't':
            out += '\t';
            ++i;
            continue;
        case 'e':
            out += '\033';
            ++i;
            continue;
        case 'x':
            if (i + 3 < text.size() && hex_digit(text[i + 2]) >= 0 && hex_digit(text[i + 3]) >= 0) {
                out += static_cast<char>(hex_digit(text[i + 2]) * 16 + hex_digit(text[i + 3]));
                i += 3;
                continue;
            }
            break;
        default:
            break;
        }
        out += text[i];
    }
    return out;
}

std::string wpa_ssid_value(const std::string& ssid) {
    const bool plain = std::all_of(ssid.begin(), ssid.end(), [](unsigned char c) {
        return c >= 32 && c <= 126 && c != '"' && c != '\\';
    });
    return plain ? "\"" + ssid + "\"" : hex_bytes(ssid);
}

std::string validate_ssid(const std::string& ssid) {
    if (ssid.empty() || ssid.size() > 32) {
        LOG_ERROR_INTERNAL("Invalid SSID length: {}", ssid.size());
        return "";
    }
    if (ssid.find('\0') != std::string::npos) {
        LOG_ERROR_INTERNAL("SSID contains a NUL byte");
        return "";
    }
    return ssid;
}

namespace {
// One LIST_NETWORKS row: "id\tssid\tbssid\tflags". Splitting is tab-only, since
// SSIDs may contain spaces.
struct ListRow {
    std::string id;
    std::string ssid;
    std::string flags;
};

// Calls @p fn for each row of a raw LIST_NETWORKS reply until it returns true.
template <typename Fn> void for_each_list_row(const std::string& reply, Fn&& fn) {
    // Skip the header line ("network id / ssid / bssid / flags").
    size_t line_start = reply.find('\n');
    if (line_start == std::string::npos)
        return;
    line_start += 1;

    while (line_start < reply.size()) {
        const size_t line_end = reply.find('\n', line_start);
        const size_t line_len =
            (line_end == std::string::npos) ? std::string::npos : line_end - line_start;
        const std::string line = reply.substr(line_start, line_len);

        const size_t tab1 = line.find('\t');
        if (tab1 != std::string::npos) {
            ListRow row;
            row.id = line.substr(0, tab1);
            const size_t tab2 = line.find('\t', tab1 + 1);
            row.ssid = (tab2 == std::string::npos) ? line.substr(tab1 + 1)
                                                   : line.substr(tab1 + 1, tab2 - tab1 - 1);
            if (tab2 != std::string::npos) {
                const size_t tab3 = line.find('\t', tab2 + 1);
                if (tab3 != std::string::npos)
                    row.flags = line.substr(tab3 + 1);
            }
            if (fn(row))
                return;
        }

        if (line_end == std::string::npos)
            break;
        line_start = line_end + 1;
    }
}
} // namespace

std::string find_network_id(const std::string& list_networks_reply, const std::string& ssid) {
    if (list_networks_reply.empty() || ssid.empty())
        return {};
    std::string found;
    for_each_list_row(list_networks_reply, [&](const ListRow& row) {
        if (row.ssid == ssid || row.ssid == wpa_ssid_text(ssid)) {
            found = row.id;
            return true;
        }
        return false;
    });
    return found;
}

std::vector<std::string> find_network_ids(const std::string& list_networks_reply,
                                          const std::string& ssid) {
    std::vector<std::string> ids;
    if (ssid.empty())
        return ids;
    for_each_list_row(list_networks_reply, [&](const ListRow& row) {
        if (row.ssid == ssid || row.ssid == wpa_ssid_text(ssid))
            ids.push_back(row.id);
        return false;
    });
    return ids;
}

std::vector<std::string> list_network_ids(const std::string& list_networks_reply) {
    std::vector<std::string> ids;
    for_each_list_row(list_networks_reply, [&](const ListRow& row) {
        ids.push_back(row.id);
        return false;
    });
    return ids;
}

bool networks_left_selected(const std::string& list_networks_reply) {
    bool any_disabled = false;
    bool any_enabled = false;
    for_each_list_row(list_networks_reply, [&](const ListRow& row) {
        if (row.flags.find("[DISABLED]") != std::string::npos)
            any_disabled = true;
        else
            any_enabled = true;
        return any_disabled && any_enabled;
    });
    return any_disabled && any_enabled;
}

std::string event_network_id(const std::string& event) {
    static constexpr std::string_view kKey = "id=";
    for (size_t at = event.find(kKey); at != std::string::npos; at = event.find(kKey, at + 1)) {
        // "[id=3" or " id=3"; never the tail of "ssid=" or "bssid=".
        if (at == 0 || (event[at - 1] != '[' && event[at - 1] != ' '))
            continue;
        const size_t begin = at + kKey.size();
        size_t end = begin;
        while (end < event.size() && std::isdigit(static_cast<unsigned char>(event[end])))
            ++end;
        if (end > begin)
            return event.substr(begin, end - begin);
    }
    return {};
}

namespace {
// The value of @p key in a STATUS reply when wpa_state=COMPLETED, else "".
std::string completed_status_value(const std::string& status_reply, std::string_view key) {
    bool completed = false;
    std::string value;
    size_t start = 0;
    while (start < status_reply.size()) {
        size_t end = status_reply.find('\n', start);
        if (end == std::string::npos)
            end = status_reply.size();
        const std::string_view line(status_reply.data() + start, end - start);
        if (line == "wpa_state=COMPLETED")
            completed = true;
        else if (line.size() > key.size() && line.substr(0, key.size()) == key &&
                 line[key.size()] == '=')
            value = std::string(line.substr(key.size() + 1));
        start = end + 1;
    }
    return completed ? value : std::string();
}
} // namespace

std::string status_joined_network_id(const std::string& status_reply) {
    return completed_status_value(status_reply, "id");
}

std::string status_joined_ssid(const std::string& status_reply) {
    return wpa_ssid_from_text(completed_status_value(status_reply, "ssid"));
}

std::optional<int> priority_to_lead(const std::vector<std::pair<std::string, int>>& priorities,
                                    const std::string& id) {
    std::optional<int> own;
    std::optional<int> highest_other;
    for (const auto& [net_id, priority] : priorities) {
        if (net_id == id)
            own = priority;
        else if (!highest_other || priority > *highest_other)
            highest_other = priority;
    }
    if (!highest_other || (own && *own > *highest_other))
        return std::nullopt;
    return *highest_other + 1;
}

// Character/length rules for a PSK spliced into a quoted SET_NETWORK value.
// Pure predicate, no logging — shared by validate_wpa_string() below (which
// additionally logs which rule failed) and reconcile_saved_networks() (which
// must validate a stored PSK without any diagnostic). Declared in the header outside the __APPLE__
// guard, like find_network_id, so it can be unit-tested directly instead of
// only indirectly through platform-specific backend behaviour.
bool wpa_string_is_valid(const std::string& input) {
    for (const unsigned char c : input) {
        if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t' || c < 32 || c == 127)
            return false;
    }
    return !input.empty() && input.length() <= 255;
}

// Thin wrapper over wpa_string_is_valid(): one rule set, two behaviours. Logs
// which rule failed, by field name and length only, for the password a user
// just typed. reconcile_saved_networks() validates a stored PSK via
// wpa_string_is_valid() directly and logs nothing about it.
std::string validate_wpa_string(const std::string& input, const std::string& field_name) {
    if (wpa_string_is_valid(input))
        return input;

    if (input.empty() || input.length() > 255) {
        LOG_ERROR_INTERNAL("Invalid {} length: {}", field_name, input.length());
    } else {
        LOG_ERROR_INTERNAL("Invalid character in {}", field_name);
    }
    return "";
}

bool is_hidden_scan_ssid(const std::string& ssid) {
    static constexpr std::string_view kNulEscape = "\\x00";
    std::string_view rest = ssid;
    while (rest.substr(0, kNulEscape.size()) == kNulEscape) {
        rest.remove_prefix(kNulEscape.size());
    }
    return rest.empty();
}
} // namespace helix::wifi::detail

#if !defined(__APPLE__) && !defined(__ANDROID__)

#include "wifi_wpa_ctrl_io.h"

#include <cerrno>
#include <sstream>

namespace helix::wifi::detail {
namespace {
bool config_has_token(const std::string& config_contents, const std::string& needle) {
    size_t pos = 0;
    while ((pos = config_contents.find(needle, pos)) != std::string::npos) {
        const size_t after = pos + needle.size();
        // Reject a prefix match on a longer SSID (ssid="Home" vs ssid="Home2"):
        // the closing quote must be the final char of the token.
        const bool ends_clean = after >= config_contents.size() || config_contents[after] == '\n' ||
                                config_contents[after] == '\r' || config_contents[after] == ' ' ||
                                config_contents[after] == '\t';
        // `bssid=` and `scan_ssid=` end in the same characters, so require the
        // match to start a token rather than continue one.
        const bool starts_clean =
            pos == 0 || config_contents[pos - 1] == '\n' || config_contents[pos - 1] == '\r' ||
            config_contents[pos - 1] == ' ' || config_contents[pos - 1] == '\t';
        if (ends_clean && starts_clean)
            return true;
        pos = after;
    }
    return false;
}
} // namespace

bool wpa_config_has_network(const std::string& config_contents, const std::string& ssid) {
    if (ssid.empty())
        return false;

    // wpa_supplicant writes `\tssid="name"` inside each network block, or the
    // name's bytes in hex when one is not printable ASCII. Match the whole token
    // so a partial name ("Home" vs "HomeGuest") can't pass.
    for (const std::string& needle : {"ssid=\"" + ssid + "\"", "ssid=" + hex_bytes(ssid)}) {
        if (config_has_token(config_contents, needle))
            return true;
    }
    return false;
}

SavePersistence classify_save_result(const std::string& save_reply,
                                     const std::string& config_contents, const std::string& ssid) {
    // A failed reply is unambiguous.
    if (save_reply.compare(0, 2, "OK") != 0)
        return SavePersistence::NotPersisted;

    // "OK" only means the command was accepted. The file is the authority.
    return wpa_config_has_network(config_contents, ssid) ? SavePersistence::Persisted
                                                         : SavePersistence::NotPersisted;
}

RemovalPersistence classify_removal_result(bool conf_path_known, bool conf_readable,
                                           const std::string& conf_contents,
                                           const std::string& ssid) {
    if (!conf_path_known || !conf_readable)
        return RemovalPersistence::Unverifiable;
    return wpa_config_has_network(conf_contents, ssid) ? RemovalPersistence::StillListed
                                                       : RemovalPersistence::Verified;
}

ScanTrigger classify_scan_reply(const std::string& reply) {
    if (reply.empty())
        return ScanTrigger::NoReply;
    if (reply.compare(0, 2, "OK") == 0)
        return ScanTrigger::Started;
    if (reply.compare(0, 9, "FAIL-BUSY") == 0)
        return ScanTrigger::AlreadyBusy;
    return ScanTrigger::Failed;
}

bool ctrl_command_names_network(const std::string& cmd) {
    const size_t verb_end = cmd.find(' ');
    if (verb_end == std::string::npos)
        return false;
    static constexpr std::string_view kSuffix = "_NETWORK";
    const std::string_view verb(cmd.data(), verb_end);
    if (verb.size() < kSuffix.size() || verb.substr(verb.size() - kSuffix.size()) != kSuffix)
        return false;
    const size_t arg_end = std::min(cmd.find(' ', verb_end + 1), cmd.size());
    if (arg_end == verb_end + 1)
        return false;
    return std::all_of(cmd.begin() + static_cast<std::ptrdiff_t>(verb_end) + 1,
                       cmd.begin() + static_cast<std::ptrdiff_t>(arg_end),
                       [](unsigned char c) { return std::isdigit(c); });
}

bool ctrl_peer_gone(int err) {
    switch (err) {
    case ECONNREFUSED:
    case ENOTCONN:
    case ENOENT:
    case EPIPE:
    case ECONNRESET:
    case EDESTADDRREQ:
        return true;
    default:
        return false;
    }
}

CtrlRequestOutcome classify_ctrl_request(int wpa_ctrl_rc, int err) {
    if (wpa_ctrl_rc == 0)
        return CtrlRequestOutcome::Reply;
    if (wpa_ctrl_rc == -2)
        return CtrlRequestOutcome::TimedOut;
    if (wpa_ctrl_rc == helix::wifi::kWpaCtrlNotSent && ctrl_peer_gone(err))
        return CtrlRequestOutcome::PeerGone;
    return CtrlRequestOutcome::Failed;
}
} // namespace helix::wifi::detail

// Helper Methods (encapsulate wpa_supplicant ugliness)

std::vector<WiFiNetwork> WifiBackendWpaSupplicant::parse_scan_results(const std::string& raw) {
    std::vector<WiFiNetwork> networks;

    if (raw.empty()) {
        spdlog::debug("[WifiBackend] Empty scan results");
        return networks;
    }

    // Skip header line (bssid / frequency / signal level / flags / ssid)
    std::istringstream stream(raw);
    std::string line;
    bool skip_header = true;

    while (std::getline(stream, line)) {
        if (skip_header) {
            skip_header = false;
            continue; // Skip "bssid / frequency / signal level / flags / ssid"
        }

        if (line.empty())
            continue;

        // Parse tab-separated fields: BSSID\tfreq\tsignal\tflags\tSSID
        // Note: Hidden networks may have only 4 fields (SSID completely absent)
        std::vector<std::string> fields = split_by_tabs(line);
        if (fields.size() < 4) {
            // Truly malformed - need at least BSSID, freq, signal, flags
            spdlog::trace("[WifiBackend] Skipping malformed scan line ({} fields): {}",
                          fields.size(), line);
            continue;
        }

        std::string bssid = fields[0];
        std::string freq_str = fields[1];
        std::string signal_str = fields[2];
        std::string flags = fields[3];
        // SSID may be missing entirely for hidden networks
        const std::string ssid_text = (fields.size() >= 5) ? fields[4] : "";

        // Skip hidden networks (empty, missing or zero-byte SSID)
        if (helix::wifi::detail::is_hidden_scan_ssid(ssid_text)) {
            spdlog::trace("[WifiBackend] Skipping hidden network: {}", helix::redact::mac(bssid));
            continue;
        }
        // The real name: shown as it is, and joined with these bytes.
        std::string ssid = helix::wifi::detail::wpa_ssid_from_text(ssid_text);
        if (ssid.find('\0') != std::string::npos) {
            spdlog::trace("[WifiBackend] Skipping a network whose name holds a NUL byte: {}",
                          helix::redact::mac(bssid));
            continue;
        }

        // Parse signal strength (dBm)
        int signal_dbm = 0;
        try {
            signal_dbm = std::stoi(signal_str);
        } catch (const std::exception& e) {
            LOG_WARN_INTERNAL("Invalid signal strength '{}': {}", signal_str, e.what());
            continue;
        }

        int signal_percent = dbm_to_percentage(signal_dbm);

        // Detect security type
        bool is_secured = false;
        std::string security_type = detect_security_type(flags, is_secured);

        int freq_mhz = 0;
        try {
            freq_mhz = std::stoi(freq_str);
        } catch (const std::exception&) {
            // Ignore parse errors, keep 0
        }

        WiFiNetwork network(ssid, signal_percent, is_secured, security_type, freq_mhz);
        networks.push_back(network);

        spdlog::trace("[WifiBackend] Parsed network: '{}' {}% {} {}", helix::redact::ssid(ssid),
                      signal_percent, security_type, helix::redact::mac(bssid));
    }

    spdlog::debug("[WifiBackend] Parsed {} networks from scan results", networks.size());
    return networks;
}

std::vector<std::string> WifiBackendWpaSupplicant::split_by_tabs(const std::string& str) {
    std::vector<std::string> parts;
    std::stringstream ss(str);
    std::string part;
    while (std::getline(ss, part, '\t')) {
        parts.push_back(part);
    }
    return parts;
}

int WifiBackendWpaSupplicant::dbm_to_percentage(int dbm) {
    // -30 dBm = 100% (excellent), -90 dBm = 0% (unusable). One shared
    // mapping for every dBm-speaking backend (netd uses it directly).
    return wifi_signal_percent_from_dbm(dbm);
}

std::string WifiBackendWpaSupplicant::detect_security_type(const std::string& flags,
                                                           bool& is_secured) {
    if (flags.find("WPA3") != std::string::npos) {
        is_secured = true;
        return "WPA3";
    }
    if (flags.find("WPA2") != std::string::npos) {
        is_secured = true;
        return "WPA2";
    }
    if (flags.find("WPA") != std::string::npos) {
        is_secured = true;
        return "WPA";
    }
    if (flags.find("WEP") != std::string::npos) {
        is_secured = true;
        return "WEP";
    }
    is_secured = false;
    return "Open";
}

#endif // !__APPLE__ && !__ANDROID__
