// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend_wpa_supplicant.h"

#include "board_identity.h"
#include "core/error_reporting.h"
#include "core/log_redact.h"
#include "core/run_capture.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "lvgl.h"
#include "spdlog/fmt/fmt.h"
#include "spdlog/spdlog.h"
#include "wifi_5ghz_detection.h"
#include "wifi_country.h"
#include "wifi_regdomain.h"
#include "wifi_saved_config.h"
#include "wifi_ui_utils.h"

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
// Linux Implementation: Full wpa_supplicant integration

#include "wifi_wpa_ctrl_io.h"
#include "wpa_ctrl.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace fs = std::filesystem;

/// Resolve a client socket directory visible outside systemd's PrivateTmp.
///
/// wpa_ctrl_open() binds a UNIX datagram reply socket in /tmp by default.
/// Under PrivateTmp=true the real /tmp is a private mount — wpa_supplicant
/// (running outside the namespace) cannot sendto() the reply address, so
/// wpa_ctrl_fd_attach() blocks until timeout.
///
/// We prefer /run/helixscreen (created by RuntimeDirectory=helixscreen in the
/// service unit).  Falls back to /tmp for manual/non-systemd launches.
static const char* resolve_wpa_client_dir() {
    // RuntimeDirectory is the ideal location — visible to all processes
    if (fs::is_directory("/run/helixscreen"))
        return "/run/helixscreen";
    return nullptr; // nullptr → wpa_ctrl_open() uses its /tmp default
}

/// Normalise a wpa_supplicant control-interface value to a plain directory.
///
/// The `-O` / `ctrl_interface` value is either a bare directory
/// (e.g. Creality's `/etc/wifi/wpa_supplicant/sockets`) or the keyed form
/// `DIR=<path> GROUP=<grp>` (the standard systemd launch).  Return the <path>.
static std::string parse_wpa_ctrl_value(std::string v) {
    const std::string key = "DIR=";
    const auto pos = v.find(key);
    if (pos != std::string::npos)
        v.erase(0, pos + key.size());
    // Drop a trailing " GROUP=..." (or any other whitespace-separated token).
    const auto ws = v.find_first_of(" \t");
    if (ws != std::string::npos)
        v.erase(ws);
    return v;
}

/// Parse a wpa_supplicant config file's `ctrl_interface=` directive.
///
/// Vendor init scripts frequently launch `wpa_supplicant -c <conf>` with a
/// non-standard ctrl_interface set in the config file rather than passing
/// -O/-C on the command line, so scanning the cmdline alone would miss them.
/// The value uses the same bare-dir or `DIR=<path> GROUP=<grp>` form as -O.
/// Returns "" if the file is unreadable, has no ctrl_interface, or the value
/// is not an absolute directory path.
namespace helix::wifi::detail {
std::string read_ctrl_interface_from_conf(const std::string& conf_path) {
    std::ifstream conf(conf_path);
    if (!conf.is_open())
        return {};

    const std::string key = "ctrl_interface=";
    std::string line;
    while (std::getline(conf, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#')
            continue; // blank line or comment
        if (line.compare(first, key.size(), key) != 0)
            continue;

        std::string val = line.substr(first + key.size());
        // Trim trailing whitespace / CR (CRLF configs).
        const auto last = val.find_last_not_of(" \t\r\n");
        if (last != std::string::npos)
            val.erase(last + 1);

        std::string dir = parse_wpa_ctrl_value(std::move(val));
        // ctrl_interface may also be a DBus-style name; only accept it when it
        // resolves to an absolute filesystem directory path.
        if (!dir.empty() && dir.front() == '/')
            return dir;
    }
    return {};
}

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

/// The process table the daemon scans read. HELIX_WPA_PROC_ROOT is the test
/// seam, like HELIX_WPA_NET_SYSFS: every scan opens each live PID's cmdline,
/// and on a host with tens of thousands of processes (a container that never
/// reaps its zombies) a scan costs a second, which is enough to push init_wpa()
/// past start()'s 5 s wait.
static std::string wpa_proc_root() {
    const char* root = std::getenv("HELIX_WPA_PROC_ROOT");
    return (root != nullptr && root[0] != '\0') ? std::string(root) : "/proc";
}

/// The sysfs tree interface resolution reads (rfkill switches).
/// HELIX_WPA_SYS_ROOT is the test seam, like HELIX_WPA_PROC_ROOT.
static std::string wpa_sys_root() {
    const char* root = std::getenv("HELIX_WPA_SYS_ROOT");
    return (root != nullptr && root[0] != '\0') ? std::string(root) : "/sys";
}

/// Read an rfkill node's `soft` attribute: true when soft-blocked, nullopt
/// when it cannot be read.
static std::optional<bool> read_rfkill_soft_blocked(const std::string& rfkill_node) {
    std::ifstream soft_stream(rfkill_node + "/soft");
    int soft_blocked = 0;
    if (!(soft_stream >> soft_blocked))
        return std::nullopt;
    return soft_blocked == 1;
}

/// Inspect running processes for a `wpa_supplicant` daemon and return the
/// control-interface directory it was launched with.
///
/// The directory is whatever wpa_supplicant was launched with; some vendor
/// firmwares relocate it off the standard paths.  Auto-detecting it from the
/// live process lets us adapt without per-device patches or manual symlinks.
/// Precedence mirrors wpa_supplicant itself: `-O <dir>` overrides the control
/// directory; otherwise the `ctrl_interface` in the `-c <conf>` config file;
/// otherwise a `-C <ctrl>` value (used only when no -c is given).
/// Returns "" when not found (no daemon, no usable arg, or /proc unavailable).
/// Return the `-c <conf>` path of the running wpa_supplicant ("" if none).
///
/// Deliberately a separate walk rather than a shared scan with
/// detect_wpa_ctrl_dir_from_proc(): that function ships on every device and
/// its per-PID precedence/fallthrough is load-bearing, so it is left alone.
static std::string detect_wpa_conf_path_from_proc() {
    std::error_code ec;
    const std::string proc = wpa_proc_root();
    if (!fs::is_directory(proc, ec))
        return {};

    for (const auto& entry : fs::directory_iterator(proc, ec)) {
        if (ec)
            break;
        const std::string name = entry.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;

        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open())
            continue;
        std::vector<std::string> argv;
        std::string arg;
        while (std::getline(cmd, arg, '\0'))
            argv.push_back(arg);
        if (argv.empty() || fs::path(argv[0]).filename().string() != "wpa_supplicant")
            continue;

        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-c" && i + 1 < argv.size())
                return argv[i + 1];
            if (a.rfind("-c", 0) == 0 && a.size() > 2)
                return a.substr(2);
        }
    }
    return {};
}

static std::string detect_wpa_ctrl_dir_from_proc() {
    std::error_code ec;
    const std::string proc = wpa_proc_root();
    if (!fs::is_directory(proc, ec))
        return {};

    for (const auto& entry : fs::directory_iterator(proc, ec)) {
        if (ec)
            break;
        // PID directories only.
        const std::string name = entry.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;

        // /proc/<pid>/cmdline is NUL-separated argv.
        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open())
            continue;
        std::vector<std::string> argv;
        std::string arg;
        while (std::getline(cmd, arg, '\0'))
            argv.push_back(arg);
        if (argv.empty())
            continue;

        // argv[0] basename must be wpa_supplicant.
        if (fs::path(argv[0]).filename().string() != "wpa_supplicant")
            continue;

        // Collect the relevant flags. Each accepts a separate "-X value" or a
        // joined "-Xvalue" form. -O / -C values may be the keyed
        // "DIR=<path> GROUP=<grp>" form (parse_wpa_ctrl_value handles both).
        std::string o_dir, c_val, conf_path;
        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-O" && i + 1 < argv.size())
                o_dir = parse_wpa_ctrl_value(argv[++i]);
            else if (a.rfind("-O", 0) == 0 && a.size() > 2)
                o_dir = parse_wpa_ctrl_value(a.substr(2));
            else if (a == "-C" && i + 1 < argv.size())
                c_val = argv[++i];
            else if (a.rfind("-C", 0) == 0 && a.size() > 2)
                c_val = a.substr(2);
            else if (a == "-c" && i + 1 < argv.size())
                conf_path = argv[++i];
            else if (a.rfind("-c", 0) == 0 && a.size() > 2)
                conf_path = a.substr(2);
        }

        if (!o_dir.empty())
            return o_dir;
        if (!conf_path.empty()) {
            std::string conf_dir = helix::wifi::detail::read_ctrl_interface_from_conf(conf_path);
            if (!conf_dir.empty())
                return conf_dir;
        }
        if (!c_val.empty())
            return parse_wpa_ctrl_value(std::move(c_val));
    }
    return {};
}

/// Ordered list of directories that may hold wpa_supplicant control sockets.
///
/// Standard distros use /run/wpa_supplicant (with the legacy /var/run alias).
/// Vendor firmwares sometimes relocate the control interface — Creality's K2
/// Plus launches `wpa_supplicant ... -O /etc/wifi/wpa_supplicant/sockets`, which
/// left network discovery broken until users hand-symlinked the sockets into
/// /var/run.  We therefore (1) honour an explicit override, (2) auto-detect the
/// live -O path from the running daemon, then (3) fall back to the known-good
/// locations (including the Creality path).
static std::vector<std::string> wpa_socket_dirs() {
    std::vector<std::string> dirs;
    auto add = [&dirs](std::string d) {
        // Trim trailing slashes so de-duplication is stable.
        while (d.size() > 1 && d.back() == '/')
            d.pop_back();
        if (!d.empty() && std::find(dirs.begin(), dirs.end(), d) == dirs.end())
            dirs.push_back(std::move(d));
    };

    if (const char* env = std::getenv("HELIX_WPA_SOCKET_DIR"))
        add(env);
    add(detect_wpa_ctrl_dir_from_proc());
    add("/run/wpa_supplicant");
    add("/var/run/wpa_supplicant");
    add("/etc/wifi/wpa_supplicant/sockets"); // Creality K2 Plus / Creality OS

    return dirs;
}

/// Return the wpa_supplicant control-socket directory actually in use — the
/// first entry of wpa_socket_dirs() that exists and contains at least one
/// non-p2p control socket. Mirrors init_wpa()'s own socket search exactly (same
/// order, same is_socket + "p2p" filter) so resolve_and_store_interface()
/// probes candidates from the same directory init_wpa() just connected into.
/// A per-interface control socket: a socket that is not a p2p-dev endpoint.
static bool is_interface_ctrl_socket(const fs::path& path) {
    std::error_code ec;
    return fs::is_socket(path, ec) && path.string().find("p2p") == std::string::npos;
}

std::string WifiBackendWpaSupplicant::control_directory() {
    for (const auto& base_path : wpa_socket_dirs()) {
        std::error_code ec;
        if (!fs::is_directory(base_path, ec) || ec)
            continue;

        for (const auto& entry : fs::directory_iterator(base_path, ec)) {
            if (ec)
                break;
            if (is_interface_ctrl_socket(entry.path()))
                return base_path;
        }
    }
    return {};
}

std::string WifiBackendWpaSupplicant::proc_root() {
    return wpa_proc_root();
}

bool WifiBackendWpaSupplicant::supplicant_accepting() {
    if (helix::wifi::detail::list_wpa_daemons(wpa_proc_root()).empty())
        return false;
    const std::string dir = control_directory();
    if (dir.empty())
        return false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec)
            break;
        if (is_interface_ctrl_socket(entry.path()) &&
            check_socket_permissions(entry.path().string()).success())
            return true;
    }
    return false;
}

WifiBackendWpaSupplicant::WifiBackendWpaSupplicant(int scan_watchdog_ms, int join_watchdog_ms,
                                                   int auth_fail_resolve_ms, int monitor_check_ms)
    : hv::EventLoopThread(nullptr), conn(nullptr),
      mon_conn(nullptr), // Initialize monitor connection
      scan_watchdog_ms_(scan_watchdog_ms), join_watchdog_ms_(join_watchdog_ms),
      auth_fail_resolve_ms_(auth_fail_resolve_ms), monitor_check_ms_(monitor_check_ms),
      dhcp_(std::make_unique<helix::wifi::DhcpClientKeeper>(
          helix::board::current_info().app_starts_wifi_dhcp, helix::wifi::system_dhcp_probes())) {
    spdlog::debug("[WifiBackend] Initialized (wpa_supplicant mode)");
}

WifiBackendWpaSupplicant::~WifiBackendWpaSupplicant() {
    spdlog::trace("[WifiBackend] Destructor called");

    // Signal the init thread to abort (it checks this flag between operations)
    shutdown_requested_ = true;

    // Join the async init worker (if any) so it can't call start() into us
    // while we're tearing down.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Stop the event loop and join the thread BEFORE freeing resources.
    // This prevents the use-after-free race (GitHub issue #8) where
    // cleanup_wpa() frees conn/mon_conn while init_wpa() is still using them.
    hv::EventLoopThread::stop();
    hv::EventLoopThread::join();

    // The loop freed its hio_t handles, and closed their fds, on its way out;
    // mon_io_ points into that freed loop.
    mon_io_ = nullptr;

    // Thread is now fully stopped - safe to free resources
    cleanup_wpa();
}

WiFiError WifiBackendWpaSupplicant::start() {
    std::lock_guard<std::mutex> start_lock(start_mutex_);
    spdlog::debug("[WifiBackend] Starting wpa_supplicant backend...");
    shutdown_requested_ = false;

    WiFiError preflight_result = check_system_prerequisites();
    if (!preflight_result.success()) {
        // User-facing critical error - wpa_supplicant not running or no permissions
        // In silent mode (e.g., HomePanel signal probe), only log - don't show modals
        if (is_silent()) {
            spdlog::debug("[WifiBackend] Pre-flight failed (silent mode): {}",
                          preflight_result.technical_msg);
        } else if (preflight_result.result == WiFiResult::SERVICE_NOT_RUNNING) {
            // start() runs on the async init worker; the modal is main-thread only.
            helix::ui::queue_update("WifiBackend::service_not_running", []() {
                NOTIFY_ERROR_MODAL(
                    lv_tr("WiFi Service Not Running"), "{}",
                    lv_tr("wpa_supplicant is not running. WiFi features unavailable."));
            });
        } else if (preflight_result.result == WiFiResult::PERMISSION_DENIED) {
            helix::ui::queue_update(
                "WifiBackend::permission_denied",
                [detail = preflight_result.user_msg.empty() ? preflight_result.technical_msg
                                                            : preflight_result.user_msg]() {
                    NOTIFY_ERROR_MODAL(lv_tr("WiFi Permission Denied"), "{}", detail);
                });
        } else {
            LOG_ERROR_INTERNAL("Pre-flight check failed: {}", preflight_result.technical_msg);
        }
        return preflight_result;
    }

    if (event_loop_active()) {
        // Thread already running AND a prior init actually connected — nothing to do.
        // We gate on init_succeeded_ (not init_complete_): a *failed* prior init
        // also sets init_complete_, and keying off it here would early-return
        // success and silently skip the retry, leaving the backend permanently
        // dead after a transient first-boot failure (helixscreen#1036).
        if (init_complete_.load() && init_succeeded_.load()) {
            spdlog::debug("[WifiBackend] Already running and initialized");
            return WiFiErrorHelper::success();
        }
        // Thread running but not connected (after stop(), or a prior init failed)
        // — re-initialize the wpa connections.
        spdlog::info("[WifiBackend] (Re)initializing WiFi on existing event loop");
        init_complete_ = false;
        loop()->runInLoop(std::bind(&WifiBackendWpaSupplicant::init_wpa, this));
    } else {
        spdlog::info("[WifiBackend] Starting event loop thread");
        init_complete_ = false;
        try {
            hv::EventLoopThread::start(true, [this]() -> int {
                helix::install_thread_altstack();
                WifiBackendWpaSupplicant::init_wpa();
                return 0;
            });
        } catch (const std::exception& e) {
            return WiFiErrorHelper::connection_failed("Failed to start event loop: " +
                                                      std::string(e.what()));
        }
    }

    {
        std::unique_lock<std::mutex> lock(init_mutex_);
        if (!init_cv_.wait_for(lock, std::chrono::seconds(5),
                               [this] { return init_complete_.load(); })) {
            spdlog::error("[WifiBackend] Initialization timed out after 5 seconds");
            return WiFiError(WiFiResult::TIMEOUT, "Backend initialization timed out",
                             "WiFi system took too long to start");
        }
    }

    // init_complete_ fired, but that only means the attempt finished. If
    // init_wpa() bailed (socket not found, connect/attach failed) it dispatched
    // INIT_FAILED and left init_succeeded_ false. Report that honestly so
    // set_enabled() surfaces the failure and start_async() fires INIT_FAILED
    // (not READY) — and so the next start() retries instead of short-circuiting.
    if (!init_succeeded_.load()) {
        return WiFiErrorHelper::connection_failed(
            "wpa_supplicant init did not complete (no live control connection)");
    }

    spdlog::info("[WifiBackend] Backend initialized successfully");
    {
        const auto iface = resolved_interface();
        const std::string conf_path = (iface && !iface->conf_path.empty())
                                          ? iface->conf_path
                                          : detect_wpa_conf_path_from_proc();
        helix::wifi::remember_persistent_target(conf_path);
    }
    return WiFiErrorHelper::success();
}

void WifiBackendWpaSupplicant::start_async() {
    // Non-blocking variant: run start() on a worker thread. Fire READY on
    // success or INIT_FAILED on failure so callers can react without
    // blocking on socket discovery / event-loop startup.
    bool expected = false;
    if (!async_init_in_progress_.compare_exchange_strong(expected, true)) {
        spdlog::debug("[WifiBackend] wpa: start_async already in progress");
        return;
    }
    // Already connected — replay READY for late subscribers. A *failed* prior
    // init also sets init_complete_, so we additionally require init_succeeded_;
    // otherwise we'd falsely report READY and never retry (helixscreen#1036).
    if (init_complete_.load() && init_succeeded_.load()) {
        async_init_in_progress_ = false;
        dispatch_event("READY", "");
        return;
    }

    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Wrap — EAGAIN under thread exhaustion throws std::system_error ([L083]).
    try {
        async_init_thread_ = helix::make_thread([this]() {
            WiFiError result = start();
            bool ran_init = init_complete_.load();
            async_init_in_progress_ = false;
            if (result.success()) {
                dispatch_event("READY", "");
            } else if (!ran_init) {
                // start() failed before init_wpa() ran (preflight / thread spawn),
                // so no INIT_FAILED was dispatched there — emit it here. When
                // init_wpa() did run and fail it already dispatched INIT_FAILED;
                // re-dispatching would double-notify the manager.
                dispatch_event("INIT_FAILED", result.technical_msg);
            }
        });
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend wpa] Failed to spawn init thread: {}", e.what());
        async_init_in_progress_ = false;
        dispatch_event("INIT_FAILED", "system busy");
    }
}

void WifiBackendWpaSupplicant::stop() {
    // Join any outstanding async init worker before teardown so it can't
    // race with cleanup_wpa() running on the event loop thread.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // NOTE: We intentionally do NOT stop the EventLoopThread here.
    // libhv's EventLoopThread doesn't support restart after stop(), so we keep
    // the thread running and just cleanup wpa connections. This allows set_enabled()
    // toggle to work reliably.

    if (!init_complete_.load()) {
        spdlog::trace("[WifiBackend] Already stopped (init not complete)");
        return;
    }

    spdlog::info("[WifiBackend] Disabling WiFi backend (keeping event loop alive)");
    end_join_by_user();

    // Reset init state so is_running() returns false and start() can re-init.
    // Clear init_succeeded_ too — the control connections are about to be torn
    // down, so the backend is no longer "up".
    init_succeeded_ = false;
    init_complete_ = false;

    // THREAD SAFETY: cleanup_wpa() manipulates libhv I/O handles (hio_read_stop,
    // hio_close) which MUST run on the event loop thread. Schedule via runInLoop()
    // with synchronization to ensure cleanup completes before stop() returns.
    //
    // The promise is held in a shared_ptr captured BY VALUE into the lambda. This
    // closes a use-after-free race where stop()'s
    // 2s wait_for times out — typically because the event loop is still inside a
    // prior init_wpa() blocked on the ATTACH request for 5+ seconds — and the local
    // promise is destroyed before the queued cleanup lambda runs. The lambda would
    // then call set_value() on freed memory and crash in
    // std::__future_base::_State_baseV2::_M_do_set with PC=0. The shared_ptr keeps
    // the promise alive until the lambda releases its copy, regardless of whether
    // stop() has already returned.
    if (event_loop_active() && loop()) {
        auto cleanup_done = std::make_shared<std::promise<void>>();
        std::future<void> cleanup_future = cleanup_done->get_future();

        loop()->runInLoop([this, cleanup_done]() {
            cleanup_wpa();
            cleanup_done->set_value();
        });

        // Wait for cleanup to complete (with timeout to prevent deadlock). On
        // timeout the promise stays valid — the captured shared_ptr keeps it
        // alive until the deferred cleanup_wpa() eventually runs.
        if (cleanup_future.wait_for(std::chrono::seconds(2)) == std::future_status::timeout) {
            spdlog::warn("[WifiBackend] Cleanup timed out after 2 seconds");
        }
    } else {
        // Event loop not running - cleanup directly (safe since no I/O callbacks can fire)
        cleanup_wpa();
    }

    spdlog::debug("[WifiBackend] WiFi backend disabled");
}

// System Validation and Permission Checking

WiFiError WifiBackendWpaSupplicant::check_system_prerequisites() {
    spdlog::debug("[WifiBackend] Performing system prerequisites check");

    WiFiError hw_result = check_wifi_hardware();
    if (!hw_result.success()) {
        return hw_result;
    }

    std::vector<std::string> socket_paths = wpa_socket_dirs();
    bool socket_found = false;
    std::string accessible_socket;
    std::string unreadable_dir;

    for (const auto& base_path : socket_paths) {
        if (fs::exists(base_path) && fs::is_directory(base_path)) {
            spdlog::debug("[WifiBackend] Found wpa_supplicant directory: {}", base_path);

            // Look for interface sockets (use error_code overload to handle permission denied)
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(base_path, ec)) {
                if (ec) {
                    spdlog::debug("[WifiBackend] Cannot iterate {}: {}", base_path, ec.message());
                    break;
                }
                if (fs::is_socket(entry.path())) {
                    std::string socket_path = entry.path().string();

                    if (socket_path.find("p2p") == std::string::npos) {
                        socket_found = true;
                        spdlog::debug("[WifiBackend] Found wpa_supplicant socket: {}", socket_path);

                        WiFiError perm_result = check_socket_permissions(socket_path);
                        if (perm_result.success()) {
                            accessible_socket = socket_path;
                            break;
                        } else {
                            LOG_WARN_INTERNAL("Socket {} permission check failed: {}", socket_path,
                                              perm_result.technical_msg);
                        }
                    }
                }
            }
            if (ec && !socket_found) {
                spdlog::debug("[WifiBackend] Cannot list {}: {}", base_path, ec.message());
                if (ec == std::errc::permission_denied && unreadable_dir.empty())
                    unreadable_dir = base_path;
            }
            if (!accessible_socket.empty())
                break;
        }
    }

    if (!socket_found && !unreadable_dir.empty()) {
        return WiFiErrorHelper::permission_denied("Cannot list wpa_supplicant control directory " +
                                                  unreadable_dir +
                                                  " - check user permissions (netdev group)");
    }

    if (!socket_found) {
        return WiFiErrorHelper::service_not_running("wpa_supplicant (no control sockets found)");
    }

    if (accessible_socket.empty()) {
        return WiFiErrorHelper::permission_denied("Found wpa_supplicant sockets but cannot access "
                                                  "them - check user permissions (netdev group)");
    }

    spdlog::debug("[WifiBackend] System prerequisites check passed - accessible socket: {}",
                  accessible_socket);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::check_socket_permissions(const std::string& socket_path) {
    spdlog::trace("[WifiBackend] Checking permissions for socket: {}", socket_path);

    // Try to open a test connection (use wpa_ctrl_open2 to avoid PrivateTmp issues)
    const char* cli_dir = resolve_wpa_client_dir();
    struct wpa_ctrl* test_ctrl = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
    if (!test_ctrl) {
        int err = errno;
        std::string error_detail = "wpa_ctrl_open failed: " + std::string(strerror(err));

        if (err == EACCES || err == EPERM) {
            return WiFiErrorHelper::permission_denied(error_detail +
                                                      " (try adding user to netdev group)");
        } else if (err == ENOENT) {
            return WiFiErrorHelper::service_not_running("wpa_supplicant socket not found");
        } else if (err == ECONNREFUSED) {
            return WiFiErrorHelper::service_not_running("wpa_supplicant daemon not responding");
        } else {
            return WiFiErrorHelper::connection_failed(error_detail);
        }
    }

    // Test connection successful - close it immediately
    wpa_ctrl_close(test_ctrl);
    spdlog::debug("[WifiBackend] Socket permission check passed: {}", socket_path);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::check_wifi_hardware() {
    spdlog::trace("[WifiBackend] Checking WiFi hardware availability");

    // Check for common WiFi interface patterns in /sys/class/net
    //
    // Collect them all rather than breaking on the first hit. directory_iterator
    // order is filesystem order, so on a two-adapter device logging only the
    // first hit names whichever adapter the kernel hands back first (wlan1 on
    // an AD5X that manages wlan0), which reads as a mismatch that is not one. The managed
    // interface is resolve_and_store_interface()'s call; this check only decides
    // whether any wireless hardware exists at all.
    std::vector<std::string> wifi_ifaces;

    try {
        // Test seam mirroring HELIX_WPA_SOCKET_DIR: the fake-supplicant tests
        // pin this to a hermetic tree, because CI runners have no wlan-named
        // interface in the real /sys/class/net.
        const char* net_sysfs = std::getenv("HELIX_WPA_NET_SYSFS");
        const std::string net_path = (net_sysfs != nullptr && net_sysfs[0] != '\0')
                                         ? std::string(net_sysfs)
                                         : "/sys/class/net";
        if (fs::exists(net_path)) {
            for (const auto& entry : fs::directory_iterator(net_path)) {
                std::string iface = entry.path().filename().string();

                if (iface.find("wlan") == 0 || iface.find("wlp") == 0 || iface.find("wlx") == 0 ||
                    iface.find("wifi") == 0) {
                    // Verify it's a wireless interface by checking for wireless directory
                    std::string wireless_path = entry.path().string() + "/wireless";
                    if (fs::exists(wireless_path))
                        wifi_ifaces.push_back(iface);
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        LOG_WARN_INTERNAL("Error checking WiFi interfaces: {}", e.what());
        // Don't fail entirely - this might be a permission issue or unusual system
    }

    if (wifi_ifaces.empty()) {
        return WiFiErrorHelper::hardware_not_available();
    }

    std::sort(wifi_ifaces.begin(), wifi_ifaces.end());
    const std::string interface_name = wifi_ifaces.front();
    // Manual join — fmt::join needs fmt/ranges.h, which spdlog's bundled copy
    // does not put on the include path here (see gcode_parser.cpp:777).
    std::string iface_list;
    for (const auto& n : wifi_ifaces)
        iface_list += (iface_list.empty() ? "" : ", ") + n;
    spdlog::debug("[WifiBackend] WiFi-capable interface(s) present: {}", iface_list);

    try {
        const std::string rfkill_path = "/sys/class/rfkill";
        if (fs::exists(rfkill_path)) {
            for (const auto& entry : fs::directory_iterator(rfkill_path)) {
                std::string type_file = entry.path().string() + "/type";
                if (fs::exists(type_file)) {
                    std::ifstream type_stream(type_file);
                    std::string type;
                    if (type_stream >> type && type == "wlan") {
                        // A HARD block is a physical switch — we genuinely
                        // cannot clear it from software, so it stays fatal.
                        std::string hard_file = entry.path().string() + "/hard";
                        if (fs::exists(hard_file)) {
                            std::ifstream hard_stream(hard_file);
                            int hard_blocked;
                            if (hard_stream >> hard_blocked && hard_blocked == 1) {
                                return WiFiErrorHelper::rf_kill_blocked();
                            }
                        }

                        // A SOFT block is state OUR OWN application can set
                        // (set_radio_enabled(false)) — treating it as a fatal
                        // preflight failure means init_wpa() never runs, READY
                        // never fires, and set_radio_enabled(true) is never
                        // reachable to clear it: a permanent self-inflicted
                        // lockout that even survives a reboot, since
                        // systemd-rfkill.service persists and restores the
                        // soft block. Demote to a warning and let startup
                        // proceed so the normal unblock paths can run.
                        std::string soft_file = entry.path().string() + "/soft";
                        if (fs::exists(soft_file)) {
                            std::ifstream soft_stream(soft_file);
                            int soft_blocked;
                            if (soft_stream >> soft_blocked && soft_blocked == 1) {
                                spdlog::warn(
                                    "[WifiBackend] WiFi radio is soft rfkill-blocked ({}) — "
                                    "starting anyway so it can be cleared via set_radio_enabled",
                                    soft_file);
                            }
                        }
                        break;
                    }
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        LOG_WARN_INTERNAL("Error checking RF-kill status: {}", e.what());
        // Continue - RF-kill check is nice-to-have
    }

    spdlog::debug("[WifiBackend] WiFi hardware check passed - interface: {}", interface_name);
    return WiFiErrorHelper::success();
}

// wpa_supplicant Communication

void WifiBackendWpaSupplicant::init_wpa() {
    spdlog::trace("[WifiBackend] init_wpa() called in event loop thread");

    // Clear the success flag up front; only the fully-connected tail below sets
    // it true. Every early-return failure path therefore leaves it false.
    init_succeeded_ = false;

    // Socket discovery: Try common paths
    std::string wpa_socket;
    bool socket_found = false;

    // Try common wpa_supplicant socket paths (plus override / auto-detected / vendor)
    // Use error_code overload to handle permission denied gracefully (non-root users)
    std::vector<std::string> socket_dirs = wpa_socket_dirs();
    for (const auto& base_path : socket_dirs) {
        if (socket_found)
            break;
        if (!fs::exists(base_path) || !fs::is_directory(base_path))
            continue;

        spdlog::debug("[WifiBackend] Searching for wpa_supplicant socket in {}", base_path);

        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(base_path, ec)) {
            if (ec) {
                spdlog::debug("[WifiBackend] Cannot iterate {}: {}", base_path, ec.message());
                break;
            }
            if (fs::is_socket(entry.path())) {
                std::string socket_path = entry.path().string();

                // Filter out P2P sockets (e.g., p2p-dev-wlan0)
                if (socket_path.find("p2p") == std::string::npos) {
                    wpa_socket = socket_path;
                    socket_found = true;
                    spdlog::debug("[WifiBackend] Found wpa_supplicant socket: {}", wpa_socket);
                    break;
                }
            }
        }
    }

    auto signal_init_complete = [this]() {
        init_complete_ = true;
        init_cv_.notify_all();
    };

    if (!socket_found) {
        LOG_ERROR_INTERNAL(
            "Could not find wpa_supplicant socket in any known location "
            "(/run, /var/run, /etc/wifi/wpa_supplicant/sockets, $HELIX_WPA_SOCKET_DIR)");
        LOG_ERROR_INTERNAL("Is wpa_supplicant daemon running? Override its control dir "
                           "with HELIX_WPA_SOCKET_DIR if it uses a non-standard path.");
        dispatch_event("INIT_FAILED", "wpa_supplicant socket not found");
        signal_init_complete();
        return;
    }

    // Check for shutdown before opening connections
    if (shutdown_requested_.load()) {
        spdlog::debug("[WifiBackend] Shutdown requested during init, aborting");
        signal_init_complete();
        return;
    }

    // Use wpa_ctrl_open2() so the client reply socket is created outside
    // systemd's PrivateTmp namespace (wpa_supplicant must be able to sendto()
    // the reply address).  Falls back to default /tmp for non-systemd runs.
    const char* cli_dir = resolve_wpa_client_dir();
    if (cli_dir) {
        spdlog::debug("[WifiBackend] Using client socket dir: {}", cli_dir);
    }

    bool ctrl_open = false;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        if (conn == nullptr) {
            conn = wpa_ctrl_open2(wpa_socket.c_str(), cli_dir);
            if (conn != nullptr) {
                spdlog::debug("[WifiBackend] Opened control connection");
                ctrl_identity_ = socket_identity(wpa_socket);
            }
        }
        ctrl_open = conn != nullptr;
        ctrl_socket_path_ = wpa_socket;
        ctrl_client_dir_ = cli_dir ? cli_dir : "";
    }
    if (!ctrl_open) {
        LOG_ERROR_INTERNAL("Failed to open control connection to {}", wpa_socket);
        dispatch_event("INIT_FAILED", "Failed to connect to wpa_supplicant");
        signal_init_complete();
        return;
    }

    // Check for shutdown before opening monitor connection
    if (shutdown_requested_.load()) {
        spdlog::debug("[WifiBackend] Shutdown requested during init, aborting");
        signal_init_complete();
        return;
    }

    std::string attach_failure;
    switch (
        attach_monitor(wpa_socket, cli_dir, helix::wifi::kWpaCtrlReplyTimeoutMs, attach_failure)) {
    case MonitorAttach::Attached:
        break;
    case MonitorAttach::Aborted:
        spdlog::debug("[WifiBackend] Shutdown requested before attach, aborting");
        signal_init_complete();
        return;
    case MonitorAttach::Failed:
        LOG_ERROR_INTERNAL("{} ({})", attach_failure, wpa_socket);
        dispatch_event("INIT_FAILED", attach_failure);
        signal_init_complete();
        return;
    }

    monitor_lost_ = false;
    note_monitor_epoch();
    if (monitor_timer_ != kNoTimer)
        loop()->killTimer(monitor_timer_);
    monitor_timer_ =
        loop()->setInterval(monitor_check_ms_, [this](hv::TimerID) { check_monitor(); });

    sync_with_daemon();

    // Reached only with live control + monitor connections registered — the
    // backend is genuinely up. This is the one place init_succeeded_ goes true.
    init_succeeded_ = true;

    spdlog::debug("[WifiBackend] wpa_supplicant backend initialized successfully");
    signal_init_complete();
}

void WifiBackendWpaSupplicant::sync_with_daemon() {
    resolve_and_store_interface();
    resolve_5ghz_support();
    reconcile_saved_networks();
}

WifiBackendWpaSupplicant::MonitorAttach
WifiBackendWpaSupplicant::attach_monitor(const std::string& socket_path, const char* cli_dir,
                                         int attach_timeout_ms, std::string& why) {
    mon_conn = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
    if (mon_conn == nullptr) {
        why = "Failed to connect to wpa_supplicant monitor";
        return MonitorAttach::Failed;
    }

    // Check for shutdown before the potentially blocking ATTACH request.
    // The ATTACH request can block for seconds when wpa_supplicant is
    // unresponsive, and the destructor may be waiting.
    if (shutdown_requested_.load()) {
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
        return MonitorAttach::Aborted;
    }

    if (helix::wifi::wpa_ctrl_fd_attach(wpa_ctrl_get_fd(mon_conn), true, attach_timeout_ms) != 0) {
        why = "Failed to attach to wpa_supplicant events";
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr; // Clear member to avoid double-close
        return MonitorAttach::Failed;
    }
    spdlog::debug("[WifiBackend] Attached to wpa_supplicant event stream");

    int monfd = wpa_ctrl_get_fd(mon_conn);
    if (monfd < 0) {
        why = "Failed to initialize wpa_supplicant communication";
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr; // Clear member to avoid double-close
        return MonitorAttach::Failed;
    }
    spdlog::trace("[WifiBackend] Monitor socket fd: {}", monfd);

    // Register a duplicate of the monitor socket with libhv. Both sides close
    // the fd they hold - libhv in hio_close() and in hloop_free() when the loop
    // ends, wpa_ctrl in wpa_ctrl_close() - so one shared fd would be closed
    // twice, and the second close can land on a descriptor another thread has
    // just been handed. dup() rather than fcntl(F_DUPFD) because the sanitizers
    // intercept it, so their fd tables stay accurate.
    mon_io_ = nullptr;
    int io_fd = ::dup(monfd);
    if (io_fd >= 0) {
        ::fcntl(io_fd, F_SETFD, FD_CLOEXEC);
        mon_io_ = hio_get(loop()->loop(), io_fd);
    }
    if (mon_io_ == nullptr) {
        why = "Failed to initialize WiFi event handling";
        if (io_fd >= 0) {
            ::close(io_fd);
        }
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
        return MonitorAttach::Failed;
    }

    hio_set_context(mon_io_, this); // Store 'this' pointer for static callback
    hio_setcb_read(mon_io_, WifiBackendWpaSupplicant::_handle_wpa_events); // Static trampoline
    hio_read_start(mon_io_); // Start monitoring socket for events
    return MonitorAttach::Attached;
}

void WifiBackendWpaSupplicant::close_monitor(bool detach) {
    // Stop libhv I/O monitoring first, so no read callback fires during the
    // teardown below. This closes libhv's duplicate of the monitor socket; the
    // monitor connection's own fd stays open for the DETACH.
    if (mon_io_) {
        spdlog::trace("[WifiBackend] Stopping libhv I/O monitoring");
        hio_read_stop(mon_io_);
        hio_close(mon_io_);
        mon_io_ = nullptr;
    }

    if (mon_conn) {
        if (detach) {
            spdlog::trace("[WifiBackend] Detaching from wpa_supplicant events");
            helix::wifi::wpa_ctrl_fd_attach(wpa_ctrl_get_fd(mon_conn), false);
        }
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
    }
}

/// How long a reattach waits for the daemon's ATTACH reply. It blocks the loop
/// thread, and a daemon that just came back answers at once.
static constexpr int kMonitorReattachTimeoutMs = 2000;

void WifiBackendWpaSupplicant::request_monitor_check() {
    if (!init_succeeded_.load() || shutdown_requested_.load() || !event_loop_active() || !loop())
        return;
    if (monitor_check_queued_.exchange(true))
        return;
    // Queued, never run inline: callers hold cmd_mutex_ or sit inside the
    // monitor's own read callback.
    loop()->queueInLoop([this]() { check_monitor(); });
}

void WifiBackendWpaSupplicant::note_monitor_epoch() {
    std::lock_guard<std::mutex> lock(cmd_mutex_);
    monitor_epoch_ = ctrl_epoch_;
}

void WifiBackendWpaSupplicant::on_supplicant_lost(const char* why) {
    if (!monitor_lost_) {
        LOG_WARN_INTERNAL("wpa_supplicant {}; reattaching to its events when it is back", why);
    }
    monitor_lost_ = true;

    // The join's network ids belong to the daemon that is gone, and a new one
    // numbers its networks afresh: finishing the join would edit whichever
    // entries now carry those ids. Fail it, and leave the entries to
    // reconcile_saved_networks() once a daemon is back. A join started through
    // a control connection that already reached the new daemon is that
    // daemon's, and goes on.
    std::optional<PendingJoin> join;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->epoch <= monitor_epoch_) {
            join = std::move(pending_join_);
            pending_join_.reset();
        }
    }
    if (join) {
        if (join_watchdog_timer_ != kNoTimer) {
            loop()->killTimer(join_watchdog_timer_);
            join_watchdog_timer_ = kNoTimer;
        }
        spdlog::info("[WifiBackend] The join in flight ended with wpa_supplicant");
        // Keys of earlier joins that proved themselves and left their save to
        // this one. No daemon is left to SAVE_CONFIG them: HelixScreen's store
        // keeps them, and reconcile_saved_networks() hands them to the next.
        for (const auto& cred : join->carried) {
            helix::wifi::store::save({cred.ssid, cred.password});
        }
        dispatch_event("CONNECT_FAILED",
                       helix::wifi::wifi_connect_failed_event_data(WiFiResult::CONNECTION_FAILED,
                                                                   "WiFi service stopped"));
    }
}

void WifiBackendWpaSupplicant::check_monitor() {
    monitor_check_queued_ = false;
    if (!init_succeeded_.load() || shutdown_requested_.load())
        return;

    if (!monitor_lost_) {
        // The PONG comes back as an ordinary datagram on the monitor and is
        // ignored there. Only the send matters: a socket whose daemon exited
        // refuses it at once.
        if (mon_conn && (::send(wpa_ctrl_get_fd(mon_conn), "PING", 4, MSG_DONTWAIT) >= 0 ||
                         !helix::wifi::detail::ctrl_peer_gone(errno)))
            return;
        on_supplicant_lost("is gone");
    }
    // A lost monitor is closed here, never where it was found lost: that can
    // be its own read callback.
    close_monitor(/*detach=*/false);

    std::string socket_path;
    std::string cli_dir;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        socket_path = ctrl_socket_path_;
        cli_dir = ctrl_client_dir_;
    }
    std::string why;
    if (socket_path.empty() ||
        attach_monitor(socket_path, cli_dir.empty() ? nullptr : cli_dir.c_str(),
                       kMonitorReattachTimeoutMs, why) != MonitorAttach::Attached) {
        spdlog::debug("[WifiBackend] wpa_supplicant not back yet: {}", why);
        return;
    }
    // stop() or the destructor arrived during the ATTACH. Their cleanup runs
    // after this on the loop and closes what was just opened.
    if (!init_succeeded_.load() || shutdown_requested_.load())
        return;
    monitor_lost_ = false;
    spdlog::info("[WifiBackend] Reattached to wpa_supplicant events");

    // Everything the daemon announced while we were away is lost, and it is a
    // fresh process: catch up the way a start does, then report the link as
    // it stands now.
    sync_with_daemon();
    // sync's commands have taken the control connection to this daemon.
    note_monitor_epoch();
    const std::string status = send_command("STATUS");
    if (status.empty())
        return;
    if (helix::wifi::detail::status_joined_ssid(status).empty()) {
        std::string event = "<3>CTRL-EVENT-DISCONNECTED";
        handle_wpa_events(event.data(), static_cast<int>(event.size()));
        return;
    }
    report_connected();
    // Being on some network proves nothing about the join in flight: the
    // daemon may have rejoined a saved one. Only the joined network's own id
    // finishes the join; without one, the join waits for its own event.
    const std::string joined_id = helix::wifi::detail::status_joined_network_id(status);
    if (!joined_id.empty()) {
        on_connected_event("[id=" + joined_id + "]");
    }
}

// Why we can or cannot see the wpa config, in one log-safe line: ownership and
// mode versus our own ids, which is what separates "vendor path is root-only and
// we dropped privileges" from "the path does not resolve in our mount namespace"
// from "the file is genuinely absent". A SAVE_CONFIG that replies OK while our
// re-read finds nothing is indistinguishable between those three, and the
// distinction decides the fix. No SSIDs or PSKs — only metadata.
static std::string describe_conf_access(const std::string& path) {
    if (path.empty())
        return "path=<unresolved>";

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return fmt::format("stat failed: {} (euid={})", std::strerror(errno), ::geteuid());
    }
    const bool can_read = ::access(path.c_str(), R_OK) == 0;
    const bool can_write = ::access(path.c_str(), W_OK) == 0;
    return fmt::format("size={} mode={:04o} uid={} gid={} euid={} egid={} r={} w={}",
                       static_cast<long long>(st.st_size), st.st_mode & 07777, st.st_uid, st.st_gid,
                       ::geteuid(), ::getegid(), can_read, can_write);
}

void WifiBackendWpaSupplicant::resolve_and_store_interface() {
    helix::wifi::Roots roots;
    roots.sys = wpa_sys_root();
    roots.proc = wpa_proc_root();
    roots.ctrl = control_directory();

    if (roots.ctrl.empty()) {
        spdlog::warn(
            "[WifiBackend] Interface resolution: no wpa_supplicant control directory found");
        std::lock_guard<std::mutex> lock(iface_mutex_);
        iface_.reset();
        return;
    }

    // Each candidate gets its OWN short-lived wpa_ctrl handle, opened, probed
    // with STATUS and closed here. This deliberately does NOT touch `conn` —
    // conn stays attached to whichever socket init_wpa() already picked, and
    // resolution needs to probe the OTHER candidates too. Reusing conn would
    // make every candidate report conn's own status and silently defeat the
    // resolver.
    const char* cli_dir = resolve_wpa_client_dir();
    helix::wifi::StatusProbe probe = [cli_dir](const std::string& socket_path) -> std::string {
        struct wpa_ctrl* probe_conn = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
        if (probe_conn == nullptr)
            return {};

        char resp[4096];
        size_t len = sizeof(resp) - 1;
        const std::string cmd = "STATUS";
        int result = helix::wifi::wpa_ctrl_fd_request(wpa_ctrl_get_fd(probe_conn), cmd.c_str(),
                                                      cmd.length(), resp, &len);
        wpa_ctrl_close(probe_conn);

        if (result != 0 || len >= sizeof(resp))
            return {};
        resp[len] = '\0';
        return std::string(resp, len);
    };

    auto resolved = helix::wifi::resolve_interface(roots, probe);

    {
        std::lock_guard<std::mutex> lock(iface_mutex_);
        iface_ = resolved;
    }

    // Seed radio_enabled_ from the actual hardware state. The atomic
    // defaults to true, so without a real rfkill read a radio already
    // soft-blocked at process start (the block survives a reboot; see
    // check_wifi_hardware()) would show the UI toggle ON over a radio that
    // cannot associate. No rfkill node at all means there is nothing to
    // query; default to enabled rather than reporting a false "off".
    {
        bool hw_radio_enabled = true;
        if (resolved && !resolved->rfkill_node.empty()) {
            hw_radio_enabled = !read_rfkill_soft_blocked(resolved->rfkill_node).value_or(false);
        }
        radio_enabled_ = hw_radio_enabled;
        spdlog::debug("[WifiBackend] radio_enabled_ seeded from hardware: {}", hw_radio_enabled);
    }

    // Debug bundles carry no process list, so log enough for a bundle to show
    // whether a second wpa_supplicant was the reason SAVE_CONFIG "failed".
    // Interface names and paths are not secrets; SSIDs and PSKs never appear.
    for (const auto& d : helix::wifi::detail::list_wpa_daemons(roots.proc)) {
        spdlog::info("[WifiBackend] wpa_supplicant pid={} -i='{}' -c='{}'", d.pid, d.iface,
                     d.conf_path);
    }
    if (resolved) {
        // describe_conf_access() supersedes the bare writable= flag: on the
        // reporter's AD5X that flag was false while SAVE_CONFIG replied OK, and
        // "not writable by us" and "wpa cannot write it either" are different
        // claims that the flag alone cannot separate.
        spdlog::info("[WifiBackend] Managing {} via {} (conf='{}' [{}], rfkill='{}')",
                     resolved->netdev, resolved->ctrl_socket, resolved->conf_path,
                     describe_conf_access(resolved->conf_path),
                     resolved->rfkill_node.empty() ? "none" : resolved->rfkill_node);
    } else {
        spdlog::warn("[WifiBackend] Interface resolution inconclusive — using legacy detection");
    }
}

std::optional<helix::wifi::WifiInterface> WifiBackendWpaSupplicant::resolved_interface() const {
    std::lock_guard<std::mutex> lock(iface_mutex_);
    return iface_;
}

void WifiBackendWpaSupplicant::cleanup_wpa() {
    // A scan outstanding at teardown dies with the connections: clear the
    // obligation's internal state (so a start() reuse begins clean) but
    // dispatch nothing — the manager resolves its scheduler when IT stops the
    // backend (WifiBackend::trigger_scan's contract, prestonbrown/helixscreen
    // #1405). This runs on the loop thread from stop()'s scheduled cleanup,
    // or after the loop's death from the destructor (resolve_scan guards the
    // killTimer for that path).
    resolve_scan();
    // A join in flight dies with the connections too: its unproven entry goes
    // while the control connection still stands, and the next start()
    // re-enables what it left disabled (reconcile_saved_networks()).
    if (const auto join = take_pending_join(); join && conn) {
        IdScope ids(*this, join->epoch);
        if (join->added) {
            send_command("REMOVE_NETWORK " + join->id);
        }
        // Left disabled, the others would read as radio-off at the next
        // start, and nothing would re-enable them.
        if (radio_enabled_.load()) {
            send_command("ENABLE_NETWORK all");
        }
        persist_carried(*join);
    }
    for (hv::TimerID* timer : {&join_watchdog_timer_, &monitor_timer_}) {
        if (*timer != kNoTimer) {
            if (event_loop_active() && loop()) {
                loop()->killTimer(*timer);
            }
            *timer = kNoTimer;
        }
    }
    monitor_lost_ = false;

    spdlog::trace("[WifiBackend] Cleaning up wpa_supplicant connections");
    close_monitor(/*detach=*/true);

    // Close control connection (under lock to avoid closing while send_command is using it)
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        if (conn) {
            spdlog::trace("[WifiBackend] Closing wpa_supplicant control connection");
            wpa_ctrl_close(conn);
            conn = nullptr;
        }
    }

    spdlog::debug("[WifiBackend] wpa_supplicant connections cleaned up");
}

std::string WifiBackendWpaSupplicant::map_event_to_callback(const std::string& event) {
    // Map wpa_supplicant events to registered callback names
    // Only actionable events are mapped; informational events return empty string

    if (event.find("CTRL-EVENT-SCAN-RESULTS") != std::string::npos) {
        return "SCAN_COMPLETE";
    }
    if (event.find("CTRL-EVENT-CONNECTED") != std::string::npos) {
        return "CONNECTED";
    }
    if (event.find("CTRL-EVENT-DISCONNECTED") != std::string::npos) {
        return "DISCONNECTED";
    }
    if (event.find("CTRL-EVENT-REGDOM-CHANGE") != std::string::npos) {
        return "REGDOM_CHANGE";
    }
    // Auth failures can come in multiple forms
    if (event.find("CTRL-EVENT-SSID-TEMP-DISABLED") != std::string::npos &&
        event.find("WRONG_KEY") != std::string::npos) {
        return "AUTH_FAILED";
    }
    if (event.find("CTRL-EVENT-AUTH-REJECT") != std::string::npos) {
        return "AUTH_FAILED";
    }

    // Informational events - no callback needed
    // SCAN-STARTED, BSS-ADDED, BSS-REMOVED, REGDOM-BEACON-HINT, SIGNAL-CHANGE, etc.
    return "";
}

void WifiBackendWpaSupplicant::handle_wpa_events(void* data, int len) {
    if (data == nullptr || len <= 0) {
        LOG_WARN_INTERNAL("Received empty event");
        return;
    }

    std::string event = std::string(static_cast<char*>(data), len);

    spdlog::trace("[WifiBackend] Event received: {}", helix::redact::names_in_text(event));

    if (event.find("CTRL-EVENT-TERMINATING") != std::string::npos) {
        // The daemon is exiting; its socket goes with it. Handled here, on
        // the monitor that read it: nothing is queued that could later land
        // on a monitor attached after this one.
        if (init_succeeded_.load() && !monitor_lost_)
            on_supplicant_lost("is exiting");
        return;
    }

    // Determine which callback (if any) should receive this event
    std::string callback_name = map_event_to_callback(event);

    if (callback_name.empty()) {
        // Informational event - no callback needed
        spdlog::trace("[WifiBackend] Ignoring informational event (no matching callback)");
        return;
    }

    if (callback_name == "DISCONNECTED") {
        link_joined_ = false;
        dhcp_->on_link_lost();
    }

    if (callback_name == "SCAN_COMPLETE") {
        // The scan obligation's normal resolution: the real event arrived, so
        // the watchdog is no longer owed (#1407). This runs on the loop
        // thread (the monitor connection's read callback), the watchdog's
        // home turf.
        resolve_scan();
    }

    if (callback_name == "CONNECTED") {
        report_connected();
        on_connected_event(event);
        return;
    }

    dispatch_event(callback_name, event);

    if (callback_name == "AUTH_FAILED") {
        on_auth_failed_event(event);
    }
}

void WifiBackendWpaSupplicant::report_connected() {
    link_joined_ = true;
    check_dhcp_after_join();
    // The manager matches a join to the network that answered it.
    const std::string ssid = helix::wifi::detail::status_joined_ssid(send_command("STATUS"));
    dispatch_event("CONNECTED",
                   ssid.empty() ? std::string() : helix::wifi::wifi_connected_event_data(ssid));
}

void WifiBackendWpaSupplicant::_handle_wpa_events(hio_t* io, void* data, int readbyte) {
    // Static trampoline: Extract instance pointer and forward to member function
    WifiBackendWpaSupplicant* instance = static_cast<WifiBackendWpaSupplicant*>(hio_context(io));
    if (instance) {
        instance->handle_wpa_events(data, readbyte);
    } else {
        LOG_ERROR_INTERNAL("Static callback invoked with NULL context");
    }
}

/// Upper bound on stale datagrams discarded before one request. wpa_supplicant
/// owes at most one reply per timed-out request, so a handful covers any real
/// backlog; the bound keeps a misbehaving peer from holding the command lock.
static constexpr int kMaxStaleReplies = 16;

// Helper function to sanitize commands for logging (remove passwords)
static std::string sanitize_command_for_log(const std::string& cmd) {
    if (cmd.find(" psk ") != std::string::npos) {
        size_t psk_pos = cmd.find(" psk ");
        return cmd.substr(0, psk_pos + 5) + "\"[REDACTED]\"";
    }
    // SET_NETWORK <id> ssid "<name>" carries the network name.
    return helix::redact::names_in_text(cmd);
}

thread_local WifiBackendWpaSupplicant::IdScope* WifiBackendWpaSupplicant::t_id_scope_ = nullptr;

WifiBackendWpaSupplicant::IdScope::IdScope(WifiBackendWpaSupplicant& owner,
                                           std::optional<uint64_t> ids_epoch)
    : backend(owner), epoch(ids_epoch), outer(t_id_scope_) {
    t_id_scope_ = this;
}

WifiBackendWpaSupplicant::IdScope::~IdScope() {
    t_id_scope_ = outer;
}

WifiBackendWpaSupplicant::IdScope* WifiBackendWpaSupplicant::id_scope() {
    return t_id_scope_ != nullptr && &t_id_scope_->backend == this ? t_id_scope_ : nullptr;
}

std::optional<WifiBackendWpaSupplicant::SocketIdentity>
WifiBackendWpaSupplicant::socket_identity(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return std::nullopt;
    SocketIdentity id;
    id.dev = static_cast<uint64_t>(st.st_dev);
    id.ino = static_cast<uint64_t>(st.st_ino);
    id.ctime_sec = static_cast<int64_t>(st.st_ctim.tv_sec);
    id.ctime_nsec = static_cast<int64_t>(st.st_ctim.tv_nsec);
    return id;
}

bool WifiBackendWpaSupplicant::reopen_ctrl_locked(bool* new_daemon) {
    if (ctrl_socket_path_.empty())
        return false;
    const char* cli_dir = ctrl_client_dir_.empty() ? nullptr : ctrl_client_dir_.c_str();
    struct wpa_ctrl* fresh = wpa_ctrl_open2(ctrl_socket_path_.c_str(), cli_dir);
    if (fresh == nullptr)
        return false;
    if (conn)
        wpa_ctrl_close(conn);
    conn = fresh;
    // Read after the connect, so a file replaced in between reads as new. An
    // unreadable file counts as new too: its ids then fail, never cross over.
    const auto identity = socket_identity(ctrl_socket_path_);
    if (new_daemon != nullptr)
        *new_daemon = !identity || !ctrl_identity_ || !(*identity == *ctrl_identity_);
    ctrl_identity_ = identity;
    return true;
}

std::string WifiBackendWpaSupplicant::send_command(const std::string& cmd) {
    // wpa_ctrl is not thread-safe: the manager's worker pool (get_status, user
    // operations) and the event loop thread (CONNECTED's STATUS) share this
    // connection.
    std::lock_guard<std::mutex> lock(cmd_mutex_);

    if (conn == nullptr) {
        // Normal during the brief window between start_async() dispatch and
        // init_wpa() opening the control connection — UI callers (e.g. the
        // home-panel network widget) race the worker thread on boot. Keep at
        // debug so it's available when troubleshooting but doesn't surface as
        // a user-visible warning in the shipping build.
        spdlog::debug("[WifiBackend] send_command called but not connected to wpa_supplicant");
        return "";
    }

    char resp[4096];
    size_t len = sizeof(resp) - 1;

    // SECURITY: Don't log passwords
    std::string safe_cmd = sanitize_command_for_log(cmd);
    spdlog::trace("[WifiBackend] Sending command: {}", safe_cmd);

    // Anything already queued on this connection was sent before this request,
    // so it cannot be its reply: a late answer to an earlier request, or a
    // stray datagram. Left in place, wpa_ctrl_fd_request() would return it.
    for (int dropped = 0;
         dropped < kMaxStaleReplies && helix::wifi::wpa_ctrl_fd_pending(wpa_ctrl_get_fd(conn)) > 0;
         ++dropped) {
        size_t stale_len = sizeof(resp) - 1;
        if (wpa_ctrl_recv(conn, resp, &stale_len) != 0)
            break;
        spdlog::debug("[WifiBackend] Discarded a stale control reply ({} bytes) before {}",
                      stale_len, safe_cmd);
    }

    // Ids held by the calling sequence name networks of the daemon that gave
    // them out. A daemon that has replaced it may hold other networks under
    // them, and SAVE_CONFIG would write the mix to disk.
    IdScope* const scope = id_scope();
    const bool binds_to_daemon =
        helix::wifi::detail::ctrl_command_names_network(cmd) || cmd == "SAVE_CONFIG";
    auto ids_are_stale = [&]() {
        return scope != nullptr && scope->epoch && *scope->epoch != ctrl_epoch_ && binds_to_daemon;
    };
    if (ids_are_stale()) {
        spdlog::debug("[WifiBackend] Not sending {}: wpa_supplicant restarted since its sequence "
                      "began",
                      safe_cmd);
        return "";
    }

    using helix::wifi::detail::CtrlRequestOutcome;
    auto request = [&]() {
        len = sizeof(resp) - 1;
        const int rc =
            helix::wifi::wpa_ctrl_fd_request(wpa_ctrl_get_fd(conn), cmd.c_str(), cmd.length(), resp,
                                             &len, ctrl_reply_timeout_ms_.load());
        return helix::wifi::detail::classify_ctrl_request(rc, rc == 0 ? 0 : errno);
    };
    auto outcome = request();

    if (outcome == CtrlRequestOutcome::PeerGone) {
        // wpa_supplicant exited or restarted. The request never reached a
        // daemon, so a fresh connection can carry it once, unless it names a
        // network: the id was the old daemon's and may be another network now.
        // While the daemon stays down every command lands here: one warning,
        // then debug.
        const bool reopened = reopen_ctrl_locked();
        if (reopened)
            ++ctrl_epoch_;
        if (!ctrl_lost_logged_) {
            LOG_WARN_INTERNAL("wpa_supplicant refused {} on {}; {}", safe_cmd, ctrl_socket_path_,
                              reopened ? "reconnected" : "it is not accepting connections");
            ctrl_lost_logged_ = true;
        } else {
            spdlog::debug("[WifiBackend] wpa_supplicant still refusing {}", safe_cmd);
        }
        if (reopened && !helix::wifi::detail::ctrl_command_names_network(cmd) && !ids_are_stale())
            outcome = request();
        request_monitor_check();
    }

    if (outcome != CtrlRequestOutcome::Reply) {
        if (outcome != CtrlRequestOutcome::PeerGone)
            LOG_ERROR_INTERNAL("Command failed: {}", safe_cmd);
        if (outcome == CtrlRequestOutcome::TimedOut) {
            // A daemon that exits with this request queued never answers it,
            // and a restart can be done before the timeout: the reopen may
            // reach a new daemon, which needs a new epoch. A slow daemon is
            // still the one that gave out the ids, and keeps the epoch.
            bool new_daemon = false;
            if (reopen_ctrl_locked(&new_daemon)) {
                if (new_daemon)
                    ++ctrl_epoch_;
                spdlog::info("[WifiBackend] Reopened the wpa_supplicant control connection after "
                             "a timed-out request{}",
                             new_daemon ? ", to a restarted daemon" : "");
            } else {
                LOG_WARN_INTERNAL("Could not reopen the control connection to {} after a "
                                  "timeout: {}",
                                  ctrl_socket_path_, strerror(errno));
            }
        }
        return "";
    }
    if (ctrl_lost_logged_) {
        spdlog::info("[WifiBackend] wpa_supplicant is answering commands again");
        ctrl_lost_logged_ = false;
    }
    if (scope != nullptr && !scope->epoch)
        scope->epoch = ctrl_epoch_;

    // SECURITY: Validate len before using as array index
    if (len >= sizeof(resp)) {
        LOG_ERROR_INTERNAL("Response too large: {} bytes", len);
        return "";
    }

    resp[len] = '\0';

    // SECURITY: Don't log password responses
    if (cmd.find(" psk ") == std::string::npos) {
        spdlog::trace("[WifiBackend] Command response ({} bytes): {}", len, std::string(resp, len));
    } else {
        spdlog::trace("[WifiBackend] Command response ({} bytes): [REDACTED]", len);
    }

    return std::string(resp, len);
}

// WifiBackend Interface Implementation

bool WifiBackendWpaSupplicant::is_running() const {
    // "Running" means we have live wpa_supplicant connections, not merely that
    // an init attempt finished. Keying off init_succeeded_ (not init_complete_)
    // means a failed init reports as not-running, so trigger_scan()/is_enabled()
    // surface "not ready" honestly instead of a contradictory "up but every
    // command fails" state (helixscreen#1036). The event-loop thread may still
    // be alive after stop(); that's fine — init_succeeded_ is false then too.
    return init_succeeded_.load();
}

WiFiError WifiBackendWpaSupplicant::trigger_scan() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    const std::string result = send_command("SCAN");
    const auto trigger = helix::wifi::detail::classify_scan_reply(result);
    if (trigger == helix::wifi::detail::ScanTrigger::Started ||
        trigger == helix::wifi::detail::ScanTrigger::AlreadyBusy) {
        if (trigger == helix::wifi::detail::ScanTrigger::Started) {
            spdlog::debug("[WifiBackend] Scan triggered successfully");
        } else {
            spdlog::debug("[WifiBackend] SCAN already in progress (reply '{}') — results will "
                          "arrive on the in-flight scan",
                          result);
        }
        // Both replies create the completion obligation: a started scan
        // delivers CTRL-EVENT-SCAN-RESULTS, and a busy refusal rides the
        // in-flight scan's event. Either way nothing else in this backend can
        // release the manager's scheduler latch if the event never comes, so
        // arm the watchdog that bounds the promise (#1407). The timer itself
        // is armed on the loop thread — timer ids are loop-thread state.
        scan_pending_.store(true);
        if (event_loop_active() && loop()) {
            loop()->runInLoop([this]() { arm_scan_watchdog(); });
        }
        return WiFiErrorHelper::success();
    }
    if (trigger == helix::wifi::detail::ScanTrigger::NoReply) {
        return WiFiErrorHelper::connection_failed("No response from wpa_supplicant SCAN command");
    }
    return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant SCAN command failed: " + result,
                     "Failed to start network scan", "Check WiFi interface status");
}

void WifiBackendWpaSupplicant::arm_scan_watchdog() {
    // LOOP THREAD. The scan obligation: trigger_scan() returning SUCCESS
    // obligates an eventual SCAN_COMPLETE, or WiFiManager's scan scheduler
    // latches for the rest of the session. Normally the monitor connection's
    // CTRL-EVENT-SCAN-RESULTS resolves it; the watchdog covers every path
    // where that event can no longer arrive (socket death mid-scan, a busy
    // reply whose in-flight scan never finished).
    if (!scan_pending_.load() || scan_watchdog_timer_ != kNoTimer) {
        return;
    }
    scan_watchdog_timer_ = loop()->setTimeout(scan_watchdog_ms_, [this](hv::TimerID) {
        scan_watchdog_timer_ = kNoTimer;
        if (!scan_pending_.exchange(false)) {
            return;
        }
        spdlog::warn("[WifiBackend] Scan watchdog fired after {} ms with no CTRL-EVENT-SCAN-"
                     "RESULTS — resolving the completion obligation from the daemon's last "
                     "results",
                     scan_watchdog_ms_);
        dispatch_event("SCAN_COMPLETE", "");
    });
}

void WifiBackendWpaSupplicant::resolve_scan() {
    // LOOP THREAD (monitor event path, cleanup). Disarm + clear only; the
    // event path dispatches through the same generic mechanism that delivered
    // the real event, and teardown dispatches nothing — the manager owns the
    // latch at the stop boundary (WifiBackend::trigger_scan's contract).
    if (scan_watchdog_timer_ != kNoTimer) {
        if (event_loop_active() && loop()) {
            loop()->killTimer(scan_watchdog_timer_);
        }
        // A dead loop's timers died with it; the id just stops meaning anything.
        scan_watchdog_timer_ = kNoTimer;
    }
    scan_pending_.store(false);
}

// Count SSIDs that were observed on more than one band. Logged (as a count, never
// as names) so a band problem leaves a breadcrumb in the log.
static size_t count_multi_band(const std::vector<WiFiNetwork>& networks) {
    size_t n = 0;
    for (const auto& net : networks) {
        if (net.band_mask != 0 && (net.band_mask & (net.band_mask - 1)) != 0) {
            ++n;
        }
    }
    return n;
}

WiFiError WifiBackendWpaSupplicant::get_scan_results(std::vector<WiFiNetwork>& networks) {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string raw = send_command("SCAN_RESULTS");
    if (raw.empty()) {
        return WiFiErrorHelper::connection_failed(
            "No response from wpa_supplicant SCAN_RESULTS command");
    }

    if (raw.find("FAIL") != std::string::npos) {
        return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant SCAN_RESULTS failed: " + raw,
                         "Failed to retrieve scan results");
    }

    try {
        std::vector<WiFiNetwork> parsed = parse_scan_results(raw);
        // A 5 GHz network in the scan proves the radio receives the band,
        // whatever its frequency list claimed at init.
        if (!supports_5ghz_cached_ &&
            std::any_of(parsed.begin(), parsed.end(), [](const WiFiNetwork& net) {
                return (net.band_mask & WIFI_BAND_5GHZ) != 0;
            })) {
            supports_5ghz_cached_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected from scan results");
        }
        networks = wifi_merge_networks_by_ssid(parsed);
        const std::string saved_list = send_command("LIST_NETWORKS");
        for (auto& net : networks) {
            net.saved = !helix::wifi::detail::find_network_id(saved_list, net.ssid).empty();
        }
        if (networks.size() < parsed.size()) {
            spdlog::debug("[WifiBackend] Deduplicated {} networks to {} unique SSIDs",
                          parsed.size(), networks.size());
        }
        spdlog::debug("[WifiBackend] Retrieved {} unique networks ({} on multiple bands)",
                      networks.size(), count_multi_band(networks));
        return WiFiErrorHelper::success();
    } catch (const std::exception& e) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "Failed to parse scan results: " + std::string(e.what()),
                         "Error processing network scan data");
    }
}

WifiBackendWpaSupplicant::WpaConfSnapshot WifiBackendWpaSupplicant::read_wpa_conf_after_save() {
    const auto iface = resolved_interface();
    WpaConfSnapshot snap;
    snap.path =
        (iface && !iface->conf_path.empty()) ? iface->conf_path : detect_wpa_conf_path_from_proc();
    if (!snap.path.empty()) {
        std::ifstream conf(snap.path, std::ios::binary);
        if (conf.is_open()) {
            snap.contents.assign(std::istreambuf_iterator<char>(conf),
                                 std::istreambuf_iterator<char>());
            // bad() and not fail(): the stream reaches EOF normally here, so
            // failbit is expected. badbit is a real read error (EIO on a dying
            // eMMC), and a truncated read must not pass as authoritative.
            snap.readable = !conf.bad();
        }
    }
    return snap;
}

void WifiBackendWpaSupplicant::mirror_if_volatile(const std::string& conf_path) {
    // Verified present (or verified absent) is not the same as verified
    // durable: wpa_supplicant writes its config with a temp file + rename(),
    // and that rename replaces a persistence symlink with a regular file. On
    // such a platform the state we just confirmed on the volatile path is
    // sitting in RAM, not on the storage the printer actually boots from.
    if (helix::wifi::detail::is_volatile_path(conf_path) &&
        !helix::wifi::persistent_target().empty()) {
        helix::wifi::mirror_to_persistent(conf_path);
    }
}

void WifiBackendWpaSupplicant::reconcile_saved_networks() {
    IdScope ids(*this);
    // A join SELECT_NETWORK started and nothing resolved (power cut, crash, a
    // build that never re-enabled) leaves every other saved network disabled
    // in the config, with no fallback when the selected one disappears.
    std::string list_reply = send_command("LIST_NETWORKS");
    // An entry still marked unproven is what a join left behind when the
    // process died mid-join, and the others are still disabled behind it.
    const bool interrupted_join = remove_unproven_entries(list_reply);
    if (interrupted_join) {
        list_reply = send_command("LIST_NETWORKS");
    }
    if (interrupted_join || helix::wifi::detail::networks_left_selected(list_reply)) {
        spdlog::info("[WifiBackend] Reconcile: re-enabling saved networks left disabled");
        if (enable_others_unless_superseded({})) {
            send_command("SAVE_CONFIG");
            const auto conf = read_wpa_conf_after_save();
            if (!conf.path.empty()) {
                mirror_if_volatile(conf.path);
            }
        }
    }

    const auto saved = helix::wifi::store::load();
    if (saved.empty())
        return;

    size_t restored = 0;
    size_t already_present = 0;
    size_t skipped = 0;

    for (const auto& net : saved) {
        if (!helix::wifi::detail::find_network_id(list_reply, net.ssid).empty()) {
            ++already_present;
            continue;
        }

        // The store is a plain file on disk. The SSID is bounded here and sent
        // quoted or hex by wpa_ssid_value(); the PSK is spliced into a quoted
        // value, so it must pass the PSK character rules.
        const std::string clean_ssid = helix::wifi::detail::validate_ssid(net.ssid);
        if (clean_ssid.empty()) {
            spdlog::warn("[WifiBackend] Reconcile: skipping a stored network with an invalid SSID");
            ++skipped;
            continue;
        }
        // An open network's empty PSK is fine; a non-empty-but-invalid one is
        // not — same distinction connect_network() applies to the live
        // password argument. Validated via the non-logging predicate, never
        // validate_wpa_string(): that function logs the offending byte on
        // failure, and this value is a secret read back from disk, not a
        // fresh value the user just typed.
        std::string clean_psk;
        if (!net.psk.empty()) {
            if (!helix::wifi::detail::wpa_string_is_valid(net.psk)) {
                spdlog::warn("[WifiBackend] Reconcile: skipping '{}' — stored PSK failed "
                             "validation",
                             helix::redact::ssid(net.ssid));
                ++skipped;
                continue;
            }
            clean_psk = net.psk;
        }

        std::string add_result = send_command("ADD_NETWORK");
        if (add_result.empty() || add_result == "FAIL\n") {
            spdlog::warn("[WifiBackend] Reconcile: ADD_NETWORK failed for a stored network");
            ++skipped;
            continue;
        }
        std::string network_id = add_result;
        if (!network_id.empty() && network_id.back() == '\n')
            network_id.pop_back();
        if (network_id.empty() || !std::all_of(network_id.begin(), network_id.end(),
                                               [](unsigned char c) { return std::isdigit(c); })) {
            spdlog::warn("[WifiBackend] Reconcile: unexpected ADD_NETWORK reply for a stored "
                         "network");
            ++skipped;
            continue;
        }

        bool ok = send_command("SET_NETWORK " + network_id + " ssid " +
                               helix::wifi::detail::wpa_ssid_value(clean_ssid)) == "OK\n";
        if (ok) {
            ok = clean_psk.empty()
                     ? send_command("SET_NETWORK " + network_id + " key_mgmt NONE") == "OK\n"
                     : send_command("SET_NETWORK " + network_id + " psk \"" + clean_psk + "\"") ==
                           "OK\n";
        }
        if (ok)
            ok = send_command("ENABLE_NETWORK " + network_id) == "OK\n";

        if (!ok) {
            spdlog::warn("[WifiBackend] Reconcile: failed to restore a stored network — removing "
                         "the partial entry");
            send_command("REMOVE_NETWORK " + network_id);
            ++skipped;
            continue;
        }

        ++restored;
    }

    if (restored > 0) {
        send_command("SAVE_CONFIG");
        spdlog::info("[WifiBackend] Reconcile: restored {} network(s) from HelixScreen's store "
                     "into wpa_supplicant ({} already present, {} skipped, {} total stored)",
                     restored, already_present, skipped, saved.size());
    } else if (skipped > 0) {
        spdlog::warn("[WifiBackend] Reconcile: {} stored network(s) already present, {} could not "
                     "be restored ({} total stored)",
                     already_present, skipped, saved.size());
    } else {
        spdlog::debug("[WifiBackend] Reconcile: {} stored network(s), all already present in "
                      "wpa_supplicant",
                      saved.size());
    }
}

WiFiError WifiBackendWpaSupplicant::connect_network(const std::string& ssid,
                                                    const std::string& password, bool is_hidden) {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    // The SSID reaches the supplicant quoted or hex (wpa_ssid_value), so any
    // bytes are safe; the password is spliced into a quoted value and must pass
    // the PSK character rules.
    std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    std::string clean_password = helix::wifi::detail::validate_wpa_string(password, "password");
    if (!password.empty() && clean_password.empty()) {
        return WiFiErrorHelper::authentication_failed(ssid +
                                                      " (password contains invalid characters)");
    }

    spdlog::info("[WifiBackend] Connecting to network '{}'", helix::redact::ssid(clean_ssid));

    // From the first command to the SELECT that records it, this join's entry
    // is marked unproven and belongs to no pending join.
    struct BuildingJoin {
        std::atomic<int>& count;
        explicit BuildingJoin(std::atomic<int>& c) : count(c) {
            ++count;
        }
        ~BuildingJoin() {
            --count;
        }
    } building(joins_building_);
    IdScope ids(*this);

    // The join runs on an entry of its own. A saved entry for the same SSID
    // keeps its key until this one is proven: success removes it (one entry
    // per SSID, so nothing duplicate is left to roam between), failure removes
    // the new one. Nothing is saved to disk before the join resolves.
    const std::string saved_id = saved_entry_id(send_command("LIST_NETWORKS"), clean_ssid);

    std::string network_id = send_command("ADD_NETWORK");
    if (network_id.empty() || network_id == "FAIL\n") {
        NOTIFY_ERROR("{}", lv_tr("Failed to save WiFi network"));
        return WiFiErrorHelper::connection_failed("Failed to add network to wpa_supplicant");
    }
    if (network_id.back() == '\n') {
        network_id.pop_back();
    }
    // SECURITY: the id is spliced into every later command.
    if (network_id.empty() || !std::all_of(network_id.begin(), network_id.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c));
        })) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "wpa_supplicant returned invalid network ID: " + network_id,
                         "Internal WiFi error", "Try restarting WiFi services");
    }
    spdlog::debug("[WifiBackend] Joining through new network id {}", network_id);

    // Every failure below drops the entry this call added; a saved one is untouched.
    auto abandon = [&](const std::string& technical) {
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR("{}", lv_tr("Failed to save WiFi network"));
        return WiFiErrorHelper::connection_failed(technical);
    };

    if (send_command("SET_NETWORK " + network_id + " ssid " +
                     helix::wifi::detail::wpa_ssid_value(clean_ssid)) != "OK\n") {
        return abandon("Failed to configure network SSID");
    }

    // A new key for a saved network keeps that network's security settings
    // (an SAE-only router stays SAE). The entry is marked unproven until it
    // connects, so a start after a crash mid-join removes it.
    const std::string replaced_id_str =
        saved_id.empty() ? std::string()
                         : copy_entry_settings(saved_id, network_id, !clean_password.empty());
    if (send_command("SET_NETWORK " + network_id + " id_str \"" + kUnprovenIdStr + "\"") !=
        "OK\n") {
        return abandon("Failed to mark the new network entry");
    }

    // A hidden AP broadcasts no SSID, so it never appears in scan results;
    // scan_ssid=1 makes the supplicant direct-probe for it instead of
    // matching beacons only.
    if (is_hidden && send_command("SET_NETWORK " + network_id + " scan_ssid 1") != "OK\n") {
        return abandon("Failed to configure hidden network scan");
    }

    if (clean_password.empty()) {
        if (send_command("SET_NETWORK " + network_id + " key_mgmt NONE") != "OK\n") {
            return abandon("Failed to configure open network security");
        }
    } else if (send_command("SET_NETWORK " + network_id + " psk \"" + clean_password + "\"") !=
               "OK\n") {
        // Don't log the reply: it may echo the password.
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR(lv_tr("Failed to connect to '{}'. Check password."),
                     helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::authentication_failed(ssid);
    }

    if (send_command("ENABLE_NETWORK " + network_id) != "OK\n") {
        return abandon("Failed to enable network configuration");
    }

    PendingJoin join;
    join.id = network_id;
    join.ssid = clean_ssid;
    join.password = clean_password;
    join.replaces = saved_id;
    join.added = true;
    join.id_str = replaced_id_str;
    if (before_select_for_test_) {
        before_select_for_test_();
    }
    const std::string select_result = select_and_track(std::move(join));
    if (select_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to select network: {}", select_result);
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR(lv_tr("Failed to connect to '{}'"), helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::connection_failed("Failed to select network for connection");
    }

    spdlog::info("[WifiBackend] Network configuration complete, connecting to '{}'",
                 helix::redact::ssid(ssid));
    return WiFiErrorHelper::success();
}

void WifiBackendWpaSupplicant::persist_credentials(const Credentials& join,
                                                   const std::string& save_result,
                                                   const WpaConfSnapshot& conf) {
    // The reply is not trusted: the U1's wpa_supplicant answers OK and never
    // writes the file, so the credentials would live only in daemon memory and
    // die at the next power-off. The re-read config must name the SSID.
    if (helix::wifi::detail::classify_save_result(save_result, conf.contents, join.ssid) ==
        helix::wifi::detail::SavePersistence::Persisted) {
        spdlog::debug("[WifiBackend] Credentials verified on disk at {}", conf.path);
        mirror_if_volatile(conf.path);
    } else if (conf.path.empty()) {
        spdlog::warn("[WifiBackend] Cannot verify credential persistence: no -c config path "
                     "found for the running wpa_supplicant (SAVE_CONFIG replied '{}')",
                     save_result);
        helix::wifi::store::save({join.ssid, join.password});
    } else if (!conf.readable) {
        // Unreadable is not the same claim as "did not record it": wpa may
        // have written the file perfectly well where we cannot look. Our store
        // is the fallback either way; only the message differs.
        spdlog::warn("[WifiBackend] Cannot verify credential persistence: {} is not readable by "
                     "this process ({}) (SAVE_CONFIG replied '{}'), saved to HelixScreen's own "
                     "store instead",
                     conf.path, describe_conf_access(conf.path), save_result);
        helix::wifi::store::save({join.ssid, join.password});
    } else {
        spdlog::warn("[WifiBackend] {} did not record this network (SAVE_CONFIG replied '{}'), "
                     "saved to HelixScreen's own store instead",
                     conf.path, save_result);
        helix::wifi::store::save({join.ssid, join.password});
    }
}

WiFiError WifiBackendWpaSupplicant::connect_saved_network(const std::string& ssid) {
    IdScope ids(*this);
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }
    const std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    // The saved entry is used exactly as stored: no SET_NETWORK of any kind,
    // so its key is never rewritten.
    const std::string network_id = saved_entry_id(send_command("LIST_NETWORKS"), clean_ssid);
    if (network_id.empty()) {
        return WiFiError(WiFiResult::NOT_SAVED, "No saved wpa_supplicant entry for the network",
                         "This network is not saved", "Enter the network password");
    }

    spdlog::info("[WifiBackend] Connecting to saved network '{}' (id {})",
                 helix::redact::ssid(clean_ssid), network_id);

    // Selecting the network already joined makes the supplicant do nothing, so
    // no CONNECTED would ever answer this join: answer it from STATUS.
    if (helix::wifi::detail::status_joined_network_id(send_command("STATUS")) == network_id) {
        if (event_loop_active() && loop()) {
            loop()->runInLoop([this, clean_ssid]() {
                dispatch_event("CONNECTED", helix::wifi::wifi_connected_event_data(clean_ssid));
            });
        }
        return WiFiErrorHelper::success();
    }

    const std::string enable_result = send_command("ENABLE_NETWORK " + network_id);
    if (enable_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to enable saved network: {}", enable_result);
        return WiFiErrorHelper::connection_failed("Failed to enable saved network");
    }
    PendingJoin join;
    join.id = network_id;
    join.ssid = clean_ssid;
    const std::string select_result = select_and_track(std::move(join));
    if (select_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to select saved network: {}", select_result);
        return WiFiErrorHelper::connection_failed("Failed to select network for connection");
    }
    return WiFiErrorHelper::success();
}

std::string WifiBackendWpaSupplicant::select_and_track(PendingJoin join) {
    uint64_t generation = 0;
    std::string result;
    {
        // SELECT and its record are one step for enable_others_unless_superseded():
        // re-enabling cannot land between a newer join's SELECT and its record.
        std::lock_guard<std::mutex> lock(join_mutex_);
        result = send_command("SELECT_NETWORK " + join.id);
        if (result != "OK\n") {
            return result;
        }
        if (pending_join_) {
            // The superseded join's unproven entry would otherwise stay
            // enabled and be saved by the next finish, beside the real one.
            if (pending_join_->added && pending_join_->id != join.id) {
                IdScope superseded(*this, pending_join_->epoch);
                send_command("REMOVE_NETWORK " + pending_join_->id);
            }
            for (auto& cred : pending_join_->carried) {
                join.carried.push_back(std::move(cred));
            }
        }
        generation = ++join_generation_;
        join.generation = generation;
        if (IdScope* scope = id_scope(); scope != nullptr && scope->epoch) {
            join.epoch = *scope->epoch;
        } else {
            std::lock_guard<std::mutex> cmd_lock(cmd_mutex_);
            join.epoch = ctrl_epoch_;
        }
        pending_join_ = std::move(join);
    }
    // Timer ids are loop-thread state, as for the scan watchdog.
    if (event_loop_active() && loop()) {
        loop()->runInLoop(
            [this, generation]() { arm_join_watchdog(generation, join_watchdog_ms_); });
    }
    return result;
}

void WifiBackendWpaSupplicant::arm_join_watchdog(uint64_t generation, int timeout_ms) {
    if (join_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(join_watchdog_timer_);
        join_watchdog_timer_ = kNoTimer;
    }
    join_watchdog_timer_ = loop()->setTimeout(timeout_ms, [this, generation](hv::TimerID) {
        join_watchdog_timer_ = kNoTimer;
        const auto join = take_pending_join(generation);
        if (!join) {
            return;
        }
        spdlog::info("[WifiBackend] Join did not complete, re-enabling the other saved networks");
        finish_join(*join, /*joined=*/false);
    });
}

std::optional<WifiBackendWpaSupplicant::PendingJoin>
WifiBackendWpaSupplicant::take_pending_join(std::optional<uint64_t> generation) {
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (!pending_join_ || (generation && *generation != pending_join_->generation)) {
        return std::nullopt;
    }
    std::optional<PendingJoin> join = std::move(pending_join_);
    pending_join_.reset();
    return join;
}

void WifiBackendWpaSupplicant::on_connected_event(const std::string& event) {
    const std::string joined = helix::wifi::detail::event_network_id(event);
    std::optional<PendingJoin> join;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        // While the join is in flight every other network is disabled, so an
        // event without an id can only be the selected one.
        if (!pending_join_ || (!joined.empty() && joined != pending_join_->id)) {
            return;
        }
        join = std::move(pending_join_);
        pending_join_.reset();
    }
    if (join_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(join_watchdog_timer_);
        join_watchdog_timer_ = kNoTimer;
    }
    finish_join(*join, /*joined=*/true);
}

void WifiBackendWpaSupplicant::on_auth_failed_event(const std::string& event) {
    const std::string rejected = helix::wifi::detail::event_network_id(event);
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (!pending_join_ || (!rejected.empty() && rejected != pending_join_->id)) {
            return;
        }
        generation = pending_join_->generation;
    }
    // A rejected key ends the join soon, not at the join watchdog. Not at once:
    // some adapters report WRONG_KEY mid-handshake and then connect (#1050), so
    // the resolution waits out WiFiManager's grace for that CONNECTED.
    if (auth_fail_armed_generation_ == generation) {
        return;
    }
    auth_fail_armed_generation_ = generation;
    arm_join_watchdog(generation, auth_fail_resolve_ms_);
}

void WifiBackendWpaSupplicant::finish_join(const PendingJoin& join, bool joined) {
    IdScope ids(*this, join.epoch);
    const std::string list = send_command("LIST_NETWORKS");
    if (joined) {
        // The proven key replaces the entry it was typed for.
        if (!join.replaces.empty() && join.replaces != join.id) {
            send_command("REMOVE_NETWORK " + join.replaces);
        }
        if (join.added) {
            send_command("SET_NETWORK " + join.id + " id_str " +
                         (join.id_str.empty() ? std::string("\"\"") : join.id_str));
        }
        std::vector<std::pair<std::string, int>> priorities;
        for (const auto& id : helix::wifi::detail::list_network_ids(list)) {
            if (id == join.replaces && id != join.id)
                continue;
            priorities.emplace_back(id, network_priority(id));
        }
        if (const auto lead = helix::wifi::detail::priority_to_lead(priorities, join.id)) {
            send_command("SET_NETWORK " + join.id + " priority " + std::to_string(*lead));
        }
    } else if (join.added) {
        // A key that never connected is dropped; the saved entry it was typed
        // for still holds the old one.
        send_command("REMOVE_NETWORK " + join.id);
    }

    std::vector<Credentials> to_persist = join.carried;
    if (joined && join.added) {
        to_persist.push_back({join.ssid, join.password});
    }
    if (!enable_others_unless_superseded(to_persist)) {
        return;
    }

    const std::string save_result = send_command("SAVE_CONFIG");
    const auto conf = read_wpa_conf_after_save();
    for (const auto& cred : to_persist) {
        persist_credentials(cred, save_result, conf);
    }
    if (to_persist.empty() && !conf.path.empty()) {
        mirror_if_volatile(conf.path);
    }
}

bool WifiBackendWpaSupplicant::enable_others_unless_superseded(
    const std::vector<Credentials>& to_persist) {
    if (before_enable_others_for_test_) {
        before_enable_others_for_test_();
    }
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (pending_join_) {
        spdlog::debug("[WifiBackend] A newer join is in flight; leaving the others to it");
        pending_join_->carried.insert(pending_join_->carried.end(), to_persist.begin(),
                                      to_persist.end());
        return false;
    }
    const std::string enabled = send_command("ENABLE_NETWORK all");
    if (enabled.compare(0, 2, "OK") != 0) {
        LOG_WARN_INTERNAL("ENABLE_NETWORK all returned: {}", enabled);
    }
    return true;
}

namespace {
// A GET_NETWORK reply that carries a value: not empty and not FAIL.
std::optional<std::string> network_value(std::string reply) {
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r'))
        reply.pop_back();
    if (reply.empty() || reply.compare(0, 4, "FAIL") == 0 || reply.find('\n') != std::string::npos)
        return std::nullopt;
    return reply;
}
} // namespace

std::string WifiBackendWpaSupplicant::copy_entry_settings(const std::string& from,
                                                          const std::string& to, bool keyed) {
    static constexpr const char* kSettings[] = {"key_mgmt", "ieee80211w", "scan_ssid", "proto",
                                                "pairwise", "group",      "bssid",     "freq_list"};
    for (const char* field : kSettings) {
        const auto value = network_value(send_command("GET_NETWORK " + from + " " + field));
        if (!value) {
            continue;
        }
        // A typed key keeps only a key type it can be: a stale key_mgmt=NONE
        // on a secured network would never match the router.
        if (std::string_view(field) == "key_mgmt" &&
            (!keyed || (value->find("PSK") == std::string::npos &&
                        value->find("SAE") == std::string::npos))) {
            continue;
        }
        send_command("SET_NETWORK " + to + " " + field + " " + *value);
    }
    const auto id_str = network_value(send_command("GET_NETWORK " + from + " id_str"));
    if (!id_str || is_unproven_id_str(*id_str)) {
        return std::string();
    }
    return *id_str;
}

bool WifiBackendWpaSupplicant::is_unproven_id_str(const std::string& id_str) {
    return id_str == std::string("\"") + kUnprovenIdStr + "\"" || id_str == kUnprovenIdStr;
}

std::string WifiBackendWpaSupplicant::saved_entry_id(const std::string& list_networks_reply,
                                                     const std::string& ssid) {
    std::string pending_added;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->added) {
            pending_added = pending_join_->id;
        }
    }
    // A join's own unproven entry is not a saved network: replacing it, or
    // joining it as saved, would keep its marker on a network the user joined.
    for (const auto& id : helix::wifi::detail::find_network_ids(list_networks_reply, ssid)) {
        if (id == pending_added) {
            continue;
        }
        const auto id_str = network_value(send_command("GET_NETWORK " + id + " id_str"));
        if (id_str && is_unproven_id_str(*id_str)) {
            continue;
        }
        return id;
    }
    return std::string();
}

void WifiBackendWpaSupplicant::persist_carried(const PendingJoin& join) {
    if (join.carried.empty()) {
        return;
    }
    const std::string save_result = send_command("SAVE_CONFIG");
    const auto conf = read_wpa_conf_after_save();
    for (const auto& cred : join.carried) {
        persist_credentials(cred, save_result, conf);
    }
}

bool WifiBackendWpaSupplicant::remove_unproven_entries(const std::string& list_networks_reply) {
    // A join being built has marked its entry but is not recorded yet. Its
    // entry is in @p list_networks_reply only if the join began before that
    // LIST, so a check made after it covers every such entry.
    if (joins_building_.load() > 0) {
        spdlog::debug("[WifiBackend] A join is being built; leaving unproven entries to it");
        return false;
    }
    std::string in_flight;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->added)
            in_flight = pending_join_->id;
    }
    bool removed = false;
    for (const auto& id : helix::wifi::detail::list_network_ids(list_networks_reply)) {
        if (id == in_flight)
            continue;
        const auto id_str = network_value(send_command("GET_NETWORK " + id + " id_str"));
        if (id_str && is_unproven_id_str(*id_str)) {
            spdlog::info("[WifiBackend] Removing network id {} left by a join that never finished",
                         id);
            send_command("REMOVE_NETWORK " + id);
            removed = true;
        }
    }
    return removed;
}

int WifiBackendWpaSupplicant::network_priority(const std::string& id) {
    const auto value = network_value(send_command("GET_NETWORK " + id + " priority"));
    return value ? helix::text_io::parse_leading<int>(*value).value_or(0) : 0;
}

WiFiError WifiBackendWpaSupplicant::disconnect_network() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string result = send_command("DISCONNECT");
    if (result == "OK\n") {
        end_join_by_user();
        // An abandoned join must not leave the other networks disabled. After
        // DISCONNECT the supplicant stays off the air until asked to
        // reconnect, so re-enabling them joins nothing now.
        if (const auto join = take_pending_join()) {
            finish_join(*join, /*joined=*/false);
        }
        spdlog::debug("[WifiBackend] Disconnect successful");
        return WiFiErrorHelper::success();
    } else if (result.empty()) {
        return WiFiErrorHelper::connection_failed(
            "No response from wpa_supplicant DISCONNECT command");
    } else {
        return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant DISCONNECT failed: " + result,
                         "Failed to disconnect from network");
    }
}

WiFiError WifiBackendWpaSupplicant::set_radio_enabled(bool on) {
    IdScope ids(*this);
    if (!is_running())
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");

    if (on) {
        // Unblock first: ENABLE_NETWORK on a soft-blocked radio associates with
        // nothing and the user sees a toggle that flips back. A node that
        // still reads blocked after a failed unblock write must NOT report
        // success, or the UI claims "on" over a radio that cannot associate.
        // A node this user cannot write but that is not blocked (a root-owned
        // sysfs file) is the same association-only on/off as no node at all,
        // which is also all the off path could do on it.
        const auto iface = resolved_interface();
        const bool has_rfkill_node = iface && !iface->rfkill_node.empty();
        if (has_rfkill_node && !set_rfkill_soft_block(false) &&
            read_rfkill_soft_blocked(iface->rfkill_node).value_or(false)) {
            LOG_WARN_INTERNAL("Failed to clear rfkill soft-block on {}", iface->rfkill_node);
            return WiFiError(WiFiResult::RF_KILL_BLOCKED,
                             "Failed to clear rfkill soft-block on " + iface->rfkill_node,
                             "Could not turn WiFi radio on");
        }
        const std::string enabled = send_command("ENABLE_NETWORK all");
        if (enabled.compare(0, 2, "OK") != 0)
            LOG_WARN_INTERNAL("ENABLE_NETWORK all returned: {}", enabled);
        send_command("RECONNECT");
        spdlog::info("[WifiBackend] Radio enabled");
    } else {
        // Order matters: stop association while we can still talk to the
        // daemon, then block the radio. Reversed, the DISCONNECT may never
        // reach a blocked interface.
        send_command("DISCONNECT");
        // Radio off disables every network on purpose (radio on re-enables
        // them); only a join's unproven entry is dropped. Proven credentials
        // it carried are saved first, with the others enabled, so the config
        // never records the join's SELECT state.
        if (const auto join = take_pending_join()) {
            if (join->added) {
                send_command("REMOVE_NETWORK " + join->id);
            }
            if (!join->carried.empty()) {
                send_command("ENABLE_NETWORK all");
                persist_carried(*join);
            }
        }
        const std::string disabled = send_command("DISABLE_NETWORK all");
        if (disabled.compare(0, 2, "OK") != 0)
            LOG_WARN_INTERNAL("DISABLE_NETWORK all returned: {}", disabled);
        if (!set_rfkill_soft_block(true)) {
            spdlog::info("[WifiBackend] No rfkill switch — radio off is association-only");
        }
        end_join_by_user();
        spdlog::info("[WifiBackend] Radio disabled");
    }

    radio_enabled_ = on;
    return WiFiErrorHelper::success();
}

bool WifiBackendWpaSupplicant::is_radio_enabled() const {
    return radio_enabled_.load();
}

WiFiError WifiBackendWpaSupplicant::forget_network(const std::string& ssid) {
    IdScope ids(*this);
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    const std::string network_id =
        helix::wifi::detail::find_network_id(send_command("LIST_NETWORKS"), clean_ssid);

    // A credential can live ONLY in HelixScreen's own store when SAVE_CONFIG
    // never reached the vendor's config (see wifi_saved_config.h) — check
    // both places before declaring "nothing to forget".
    const auto stored = helix::wifi::store::load();
    const bool had_store_entry = std::any_of(stored.begin(), stored.end(),
                                             [&](const auto& n) { return n.ssid == clean_ssid; });

    if (network_id.empty() && !had_store_entry) {
        spdlog::debug("[WifiBackend] forget_network: no saved entry for '{}'",
                      helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::network_not_found(ssid);
    }

    if (!network_id.empty()) {
        // Forgetting the joined network ends the join; another saved one does not.
        // By id: STATUS prints the SSID escaped, which the name given here is not.
        const bool forgets_joined =
            helix::wifi::detail::status_field(send_command("STATUS"), "id") == network_id;
        const std::string remove_result = send_command("REMOVE_NETWORK " + network_id);
        if (remove_result != "OK\n") {
            LOG_ERROR_INTERNAL("Failed to remove network {}: {}", network_id, remove_result);
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             "wpa_supplicant REMOVE_NETWORK failed: " + remove_result,
                             "Failed to forget network");
        }
        if (forgets_joined) {
            end_join_by_user();
        }

        // Same persistence problem connect_network() works around: SAVE_CONFIG's
        // reply is not proof of anything, and even a genuine write can land on
        // a volatile path whose persistence symlink a PRIOR SAVE_CONFIG already
        // replaced (see wifi_saved_config.h — device-verified on a Snapmaker
        // U1). Without re-checking and mirroring here, a forget on such a
        // device clears the daemon's live state and the volatile file, while
        // the persistent file the boot process actually reads still lists the
        // network — it comes back at the next power cycle, the exact
        // resurrection bug this whole feature exists to eliminate, reached by
        // a different route.
        //
        // Opposite polarity from connect_network()'s classify_save_result():
        // there, "OK" means the SSID should now be PRESENT on disk.
        // classify_save_result() is built around that direction (its
        // Persisted/NotPersisted pair both describe "is the SSID present"),
        // so it is the wrong shape to reuse here — a successful forget wants
        // the SSID ABSENT. wpa_config_has_network() is called directly
        // instead, on the same re-read config content read_wpa_conf_after_save()
        // fetches for connect_network() too.
        const std::string save_result = send_command("SAVE_CONFIG");
        const auto conf = read_wpa_conf_after_save();

        switch (helix::wifi::detail::classify_removal_result(!conf.path.empty(), conf.readable,
                                                             conf.contents, clean_ssid)) {
        case helix::wifi::detail::RemovalPersistence::Verified:
            spdlog::debug("[WifiBackend] Removal verified on disk at {}", conf.path);
            mirror_if_volatile(conf.path);
            break;

        case helix::wifi::detail::RemovalPersistence::StillListed:
            spdlog::warn("[WifiBackend] {} still lists '{}' after REMOVE_NETWORK + SAVE_CONFIG "
                         "(reply '{}') — the daemon dropped it from memory but the on-disk "
                         "config was not updated; it may reappear at the next boot",
                         conf.path, helix::redact::ssid(clean_ssid), save_result);
            break;

        case helix::wifi::detail::RemovalPersistence::Unverifiable:
            // Do NOT mirror, and do not claim a verified removal. An unreadable
            // config is empty here, which is indistinguishable from "the SSID is
            // gone" — and reading it as the latter is what let the forgotten
            // network come back at the next boot while the log said the removal
            // had been verified.
            if (conf.path.empty()) {
                spdlog::warn("[WifiBackend] Cannot verify removal persisted: no -c config path "
                             "found for the running wpa_supplicant (SAVE_CONFIG replied '{}')",
                             save_result);
            } else {
                spdlog::warn("[WifiBackend] Cannot verify removal persisted: {} is not readable "
                             "by this process ({}) (SAVE_CONFIG replied '{}') — if the vendor "
                             "config still lists it, the network returns at the next boot",
                             conf.path, describe_conf_access(conf.path), save_result);
            }
            break;
        }

        // Independent of the file: ask the daemon whether it still knows the
        // network. This works even where the config is unreadable, so it is the
        // one removal signal that is always available — and if REMOVE_NETWORK
        // replied OK while the entry survives, the config file was never the
        // problem in the first place.
        if (!helix::wifi::detail::find_network_id(send_command("LIST_NETWORKS"), clean_ssid)
                 .empty()) {
            spdlog::warn("[WifiBackend] wpa_supplicant still lists '{}' after REMOVE_NETWORK "
                         "replied OK — the daemon did not drop it",
                         helix::redact::ssid(clean_ssid));
        }
    }

    // Drop from HelixScreen's own store too, regardless of whether wpa_supplicant
    // had an entry — reconcile_saved_networks() re-adds anything left in the
    // store at the next backend init (every boot), which would silently undo
    // this forget the moment the printer power-cycles.
    helix::wifi::store::remove(clean_ssid);

    spdlog::info("[WifiBackend] Forgot network '{}'", helix::redact::ssid(clean_ssid));
    return WiFiErrorHelper::success();
}

bool WifiBackendWpaSupplicant::set_rfkill_soft_block(bool blocked) {
    const auto iface = resolved_interface();
    if (!iface || iface->rfkill_node.empty())
        return false;

    const std::string path = iface->rfkill_node + "/soft";
    std::ofstream f(path);
    if (!f.is_open()) {
        spdlog::debug("[WifiBackend] Cannot open {} — no rfkill control", path);
        return false;
    }
    f << (blocked ? "1" : "0");
    // operator<< only formats into the stream's userspace buffer — it does
    // not by itself trigger the write(2) into the sysfs node. Force that now
    // and check the state AFTER the flush, or a real write failure (denied
    // permission, driver quirk) reads as success because formatting always
    // succeeds.
    f.flush();
    if (!f.good()) {
        spdlog::debug("[WifiBackend] Write to {} failed", path);
        return false;
    }
    return true;
}

std::string WifiBackendWpaSupplicant::lookup_ipv4(const std::string& netdev) const {
    return ipv4_lookup_ ? ipv4_lookup_(netdev) : helix::ui::wifi::iface_global_ipv4(netdev);
}

void WifiBackendWpaSupplicant::end_join_by_user() {
    link_joined_ = false;
    const auto iface = resolved_interface();
    dhcp_->release(iface ? iface->netdev : std::string());
}

void WifiBackendWpaSupplicant::check_dhcp_after_join() {
    if (!link_joined_ || !dhcp_->join_pending()) {
        return;
    }
    const auto iface = resolved_interface();
    if (!iface || iface->netdev.empty()) {
        return;
    }
    const bool has_ipv4 = !lookup_ipv4(iface->netdev).empty();
    const auto outcome =
        dhcp_->on_joined(iface->netdev, has_ipv4, std::chrono::steady_clock::now());
    if (outcome == helix::wifi::DhcpClientKeeper::Outcome::Waiting && event_loop_active() &&
        loop()) {
        // Ask again once the grace is over; a later read or event may decide it first.
        loop()->setTimeout(static_cast<int>(helix::wifi::DhcpClientKeeper::kStartGrace.count()) +
                               250,
                           [this](hv::TimerID) { check_dhcp_after_join(); });
    }
    if (dhcp_->client_pid() > 0) {
        watch_other_carriers();
    }
}

void WifiBackendWpaSupplicant::watch_other_carriers() {
    if (carrier_timer_ != kNoTimer || !event_loop_active() || !loop()) {
        return;
    }
    const auto own_iface = [this]() {
        const auto iface = resolved_interface();
        return iface ? iface->netdev : std::string();
    };
    // The first reading is the baseline a later change is measured against.
    dhcp_->on_other_carriers(helix::wifi::detail::other_carriers(wpa_sys_root(), own_iface()),
                             std::chrono::steady_clock::now());
    carrier_timer_ = loop()->setInterval(kCarrierPollMs, [this, own_iface](hv::TimerID) {
        if (dhcp_->client_pid() <= 0) {
            loop()->killTimer(carrier_timer_);
            carrier_timer_ = kNoTimer;
            return;
        }
        dhcp_->on_other_carriers(helix::wifi::detail::other_carriers(wpa_sys_root(), own_iface()),
                                 std::chrono::steady_clock::now());
    });
}

WifiBackend::ConnectionStatus WifiBackendWpaSupplicant::get_status() {
    ConnectionStatus status = {};
    status.connected = false;
    bool state_known = false;

    std::string raw_status = send_command("STATUS");
    if (raw_status.empty()) {
        // send_command already logs (at debug) when conn is null during the
        // startup race; post-init empty responses propagate upward as
        // status.connected=false which is the correct observable behavior.
        spdlog::debug("[WifiBackend] Empty STATUS response");
        return status;
    }

    std::istringstream stream(raw_status);
    std::string line;

    while (std::getline(stream, line)) {
        if (line.empty())
            continue;

        size_t eq_pos = line.find('=');
        if (eq_pos == std::string::npos)
            continue;

        std::string key = line.substr(0, eq_pos);
        std::string value = line.substr(eq_pos + 1);

        if (key == "wpa_state") {
            state_known = true;
            status.connected = (value == "COMPLETED");
        } else if (key == "ssid") {
            status.ssid = helix::wifi::detail::wpa_ssid_from_text(value);
        } else if (key == "bssid") {
            status.bssid = value;
        } else if (key == "address") {
            status.mac_address = value;
        } else if (key == "ip_address") {
            status.ip_address = value;
        } else if (key == "freq") {
            try {
                status.frequency_mhz = std::stoi(value);
            } catch (const std::exception&) {
                // Ignore parse errors
            }
        }
    }

    // If connected, get additional signal info via SIGNAL_POLL
    if (status.connected) {
        std::string signal_raw = send_command("SIGNAL_POLL");
        if (!signal_raw.empty()) {
            std::istringstream signal_stream(signal_raw);
            std::string signal_line;

            while (std::getline(signal_stream, signal_line)) {
                size_t eq_pos = signal_line.find('=');
                if (eq_pos == std::string::npos)
                    continue;

                std::string key = signal_line.substr(0, eq_pos);
                std::string value = signal_line.substr(eq_pos + 1);

                if (key == "RSSI") {
                    try {
                        int rssi_dbm = std::stoi(value);
                        status.signal_strength = dbm_to_percentage(rssi_dbm);
                    } catch (const std::exception& e) {
                        spdlog::trace("[WifiBackend] Invalid RSSI value '{}': {}", value, e.what());
                    }
                    break; // Found what we need
                }
            }
        }
    }

    // STATUS prints the interface's address in every state, so a link that
    // dropped still carries the address it had until DHCP gives it up.
    if (!status.connected) {
        status.ip_address.clear();
    }
    // STATUS leaves out ip_address on some builds while the kernel holds one.
    if (status.connected && status.ip_address.empty()) {
        if (const auto iface = resolved_interface(); iface && !iface->netdev.empty()) {
            status.ip_address = lookup_ipv4(iface->netdev);
        }
    }
    status.awaiting_ipv4 = status.connected && status.ip_address.empty();

    // A join made before this backend started brings no CONNECTED event.
    if (status.connected) {
        link_joined_ = true;
        if (dhcp_->join_pending() && event_loop_active() && loop()) {
            loop()->runInLoop([this]() { check_dhcp_after_join(); });
        }
    } else if (state_known && link_joined_.exchange(false)) {
        dhcp_->on_link_lost();
    }

    // Only log when status actually changes (reduces log noise)
    bool status_changed =
        (status.connected != last_logged_status_.connected ||
         status.ssid != last_logged_status_.ssid ||
         status.ip_address != last_logged_status_.ip_address ||
         std::abs(status.signal_strength - last_logged_status_.signal_strength) > 5);

    if (status_changed) {
        spdlog::trace("[WifiBackend] Status: connected={} ssid='{}' ip='{}' signal={}%",
                      status.connected, helix::redact::ssid(status.ssid), status.ip_address,
                      status.signal_strength);
        last_logged_status_ = status;
    }

    return status;
}

WiFiError WifiBackendWpaSupplicant::get_country(std::string& code) {
    code.clear();
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started");
    }
    // The kernel's domain is what the radio runs under. wpa_supplicant's
    // GET country reads only its own config, which is unset wherever the
    // domain came from somewhere else (cfg80211's ieee80211_regdom, crda).
    if (const auto kernel = helix::wifi::regdomain::read_country()) {
        code = *kernel;
        return WiFiErrorHelper::success();
    }
    const std::string reply = send_command("GET country");
    if (reply.empty()) {
        return WiFiErrorHelper::connection_failed("No response from wpa_supplicant GET country");
    }
    // "FAIL" is how wpa_supplicant says no country is configured.
    code = helix::wifi::country::parse_wpa_get_country(reply);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::set_country(const std::string& code) {
    IdScope ids(*this);
    const std::string clean = helix::wifi::country::normalize(code);
    if (clean.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "Not an ISO 3166-1 alpha-2 country");
    }
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started");
    }
    const std::string reply = send_command("SET country " + clean);
    if (reply.rfind("OK", 0) != 0) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "wpa_supplicant SET country " + clean + " failed: " + reply);
    }
    // The setting is reapplied at every start, so a SAVE_CONFIG that does not
    // persist costs only the window before HelixScreen starts.
    const std::string save = send_command("SAVE_CONFIG");
    spdlog::info("[WifiBackend] Country set to {} (SAVE_CONFIG: {})", clean,
                 save.rfind("OK", 0) == 0 ? "ok" : "not saved");
    return WiFiErrorHelper::success();
}

bool WifiBackendWpaSupplicant::supports_5ghz() const {
    return supports_5ghz_cached_;
}

void WifiBackendWpaSupplicant::resolve_5ghz_support() {
    try {
        if (supports_5ghz_resolved_)
            return;

        // Try wpa_supplicant GET_CAPABILITY freq
        std::string freq_resp = send_command("GET_CAPABILITY freq");
        if (wifi_parse_freq_list_has_5ghz(freq_resp)) {
            supports_5ghz_cached_ = true;
            supports_5ghz_resolved_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected via GET_CAPABILITY freq");
            return;
        }

        // Fallback: try iw phy info
        // Find phy name from /sys/class/net/wlan0/phy80211/name (or similar)
        int iw_exit = -1;
        const std::string iw_output = helix::run_capture("iw phy phy0 info 2>/dev/null", iw_exit);
        if (wifi_parse_iw_phy_has_5ghz(iw_output)) {
            supports_5ghz_cached_ = true;
            supports_5ghz_resolved_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected via iw phy info");
            return;
        }

        supports_5ghz_resolved_ = true;
        spdlog::debug("[WifiBackend] No 5GHz support detected (2.4GHz only)");
    } catch (const std::exception& e) {
        spdlog::warn("[WifiBackend] Error detecting 5GHz support: {}", e.what());
        supports_5ghz_resolved_ = true;
        // Keep cached = false (safe default)
    }
}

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

#else
// macOS Stub Implementation: No-op for simulator

// Empty file - all methods are inline in header

#endif // !__APPLE__ && !__ANDROID__
