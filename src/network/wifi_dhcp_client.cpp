// SPDX-License-Identifier: GPL-3.0-or-later
#include "wifi_dhcp_client.h"

#include "app_globals.h"
#include "system/child_process.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace fs = std::filesystem;

namespace helix::wifi {

DhcpClientKeeper::DhcpClientKeeper(bool enabled, Probes probes,
                                   std::chrono::milliseconds start_grace)
    : enabled_(enabled), probes_(std::move(probes)), start_grace_(start_grace) {}

// The client outlives the app on purpose: the next instance finds it serving the
// interface and leaves the address in place.
DhcpClientKeeper::~DhcpClientKeeper() = default;

void DhcpClientKeeper::reap_locked() {
    if (pid_ > 0 && probes_.exited && probes_.exited(pid_)) {
        spdlog::info("[DhcpClient] Our DHCP client (pid {}) has exited", pid_);
        pid_ = -1;
    }
}

DhcpClientKeeper::Outcome DhcpClientKeeper::on_joined(const std::string& iface, bool has_ipv4,
                                                      Clock::time_point now) {
    if (!enabled_) {
        return Outcome::Disabled;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    reap_locked();
    if (decided_) {
        return Outcome::AlreadyHandled;
    }
    if (has_ipv4) {
        decided_ = true;
        return Outcome::HasAddress;
    }
    if (!joined_at_) {
        joined_at_ = now;
    }
    if (now - *joined_at_ < start_grace_) {
        return Outcome::Waiting;
    }
    decided_ = true;
    if (pid_ > 0) {
        return Outcome::OurClientRuns;
    }
    if (iface.empty()) {
        return Outcome::StartFailed;
    }
    if (probes_.client_serves && probes_.client_serves(iface)) {
        spdlog::debug("[DhcpClient] A DHCP client already serves {}", iface);
        return Outcome::OtherClient;
    }
    const pid_t pid = probes_.start ? probes_.start(iface) : -1;
    if (pid <= 0) {
        spdlog::warn("[DhcpClient] Could not start a DHCP client on {}", iface);
        return Outcome::StartFailed;
    }
    pid_ = pid;
    spdlog::info("[DhcpClient] Joined without an address and no DHCP client serves {}; "
                 "started one (pid {})",
                 iface, pid);
    return Outcome::Started;
}

void DhcpClientKeeper::on_link_lost() {
    std::lock_guard<std::mutex> lock(mutex_);
    reap_locked();
    decided_ = false;
    joined_at_.reset();
}

void DhcpClientKeeper::release(const std::string& iface) {
    if (!enabled_) {
        return;
    }
    pid_t pid = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        decided_ = false;
        joined_at_.reset();
        reap_locked();
        std::swap(pid, pid_);
    }
    // Stopping can take seconds; the lock stays free for the event loop meanwhile.
    if (pid > 0) {
        spdlog::info("[DhcpClient] Stopping our DHCP client (pid {})", pid);
        if (probes_.stop) {
            probes_.stop(pid);
        }
    } else if (!iface.empty() && probes_.stop_orphan) {
        probes_.stop_orphan(iface);
    }
}

bool DhcpClientKeeper::on_other_carriers(const std::string& carriers, Clock::time_point now) {
    // The signal goes out under the lock: release() reaps the pid under it too,
    // so the pid signalled is never one the kernel has handed to someone else.
    std::lock_guard<std::mutex> lock(mutex_);
    reap_locked();
    if (pid_ <= 0) {
        carriers_.reset();
        pending_readings_ = 0;
        return false;
    }
    if (!carriers_) {
        carriers_ = carriers;
        return false;
    }
    if (*carriers_ == carriers) {
        pending_readings_ = 0;
        return false;
    }
    if (pending_readings_ > 0 && pending_carriers_ == carriers) {
        ++pending_readings_;
    } else {
        pending_carriers_ = carriers;
        pending_readings_ = 1;
    }
    if (pending_readings_ < kCarrierSettleReadings ||
        (last_renew_ && now - *last_renew_ < kMinRenewGap)) {
        return false;
    }
    spdlog::info("[DhcpClient] Another link's carrier changed ({}); renewing so the Wi-Fi "
                 "route is ranked again",
                 carriers);
    carriers_ = carriers;
    pending_readings_ = 0;
    last_renew_ = now;
    if (probes_.renew) {
        probes_.renew(pid_);
    }
    return true;
}

pid_t DhcpClientKeeper::client_pid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pid_;
}

bool DhcpClientKeeper::join_pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_ && !decided_;
}

namespace detail {

namespace {

std::string basename_of(const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool names_iface(const std::vector<std::string>& argv, const std::string& iface) {
    return std::find(argv.begin() + 1, argv.end(), iface) != argv.end();
}

/// BusyBox udhcpc's short options that take a value.
constexpr std::string_view kUdhcpcValueOpts = "cCVHhFiprsTtAOxP";

/// The interface a udhcpc command line names with -i, or "" (BusyBox then
/// serves eth0).
std::string udhcpc_iface(const std::vector<std::string>& argv) {
    std::string iface;
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (a.rfind("--interface=", 0) == 0) {
            iface = a.substr(12);
            continue;
        }
        if (a == "--interface") {
            if (i + 1 < argv.size())
                iface = argv[++i];
            continue;
        }
        if (a.size() < 2 || a[0] != '-' || a[1] == '-') {
            continue;
        }
        // A cluster of short options: the first that takes a value takes the
        // rest of the word, or the next word.
        for (size_t c = 1; c < a.size(); ++c) {
            if (kUdhcpcValueOpts.find(a[c]) == std::string_view::npos) {
                continue;
            }
            std::string value;
            if (c + 1 < a.size()) {
                value = a.substr(c + 1);
            } else if (i + 1 < argv.size()) {
                value = argv[++i];
            }
            if (a[c] == 'i') {
                iface = value;
            }
            break;
        }
    }
    return iface;
}

/// dhclient's options that take a value.
bool dhclient_value_opt(const std::string& a) {
    static const char* const kOpts[] = {
        "-cf",      "-lf", "-pf", "-sf", "-s", "-g", "-p", "-e", "-df", "-n6", "--prefix-len-hint",
        "--timeout"};
    return std::any_of(std::begin(kOpts), std::end(kOpts), [&a](const char* o) { return a == o; });
}

bool dhclient_names(const std::vector<std::string>& argv, const std::string& iface) {
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (dhclient_value_opt(a)) {
            ++i;
        } else if (a == iface) {
            return true;
        }
    }
    return false;
}

bool names_any(const std::vector<std::string>& argv, const std::vector<std::string>& ifaces) {
    return std::any_of(ifaces.begin(), ifaces.end(),
                       [&argv](const std::string& i) { return names_iface(argv, i); });
}

std::vector<std::string> list_ifaces(const std::string& sys_root) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(sys_root + "/class/net", ec)) {
        out.push_back(entry.path().filename().string());
    }
    return out;
}

} // namespace

bool argv_serves_iface(const std::vector<std::string>& argv, const std::string& iface,
                       const std::vector<std::string>& known_ifaces) {
    if (argv.empty() || iface.empty()) {
        return false;
    }
    if (basename_of(argv[0]) == "busybox" && argv.size() > 1) {
        return argv_serves_iface({argv.begin() + 1, argv.end()}, iface, known_ifaces);
    }
    const std::string name = basename_of(argv[0]);
    if (name == "systemd-networkd") {
        return true;
    }
    if (name == "udhcpc") {
        return udhcpc_iface(argv) == iface;
    }
    if (name == "dhclient") {
        return dhclient_names(argv, iface);
    }
    if (name == "dhcpcd") {
        return names_iface(argv, iface) || !names_any(argv, known_ifaces);
    }
    return false;
}

bool dhcp_client_serves(const std::string& proc_root, const std::string& sys_root,
                        const std::string& iface) {
    const std::vector<std::string> known = list_ifaces(sys_root);
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(proc_root, ec)) {
        const std::string pid_name = entry.path().filename().string();
        if (pid_name.empty() || !std::all_of(pid_name.begin(), pid_name.end(),
                                             [](unsigned char c) { return std::isdigit(c); })) {
            continue;
        }
        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open()) {
            continue;
        }
        std::vector<std::string> argv;
        std::string arg;
        while (std::getline(cmd, arg, '\0')) {
            argv.push_back(arg);
        }
        if (argv_serves_iface(argv, iface, known)) {
            return true;
        }
    }
    return false;
}

std::string other_carriers(const std::string& sys_root, const std::string& own_iface) {
    std::vector<std::string> names = list_ifaces(sys_root);
    std::sort(names.begin(), names.end());
    std::string out;
    for (const auto& name : names) {
        if (name == own_iface || name == "lo") {
            continue;
        }
        std::ifstream in(sys_root + "/class/net/" + name + "/carrier");
        std::string value;
        const bool up = in.is_open() && std::getline(in, value) && value == "1";
        if (!out.empty()) {
            out += ' ';
        }
        out += name + (up ? "=1" : "=0");
    }
    return out;
}

std::string dhcp_client_pidfile(const std::string& iface) {
    return "/tmp/helix-udhcpc." + iface + ".pid";
}

std::vector<std::string> dhcp_client_argv(const std::string& iface, const std::string& script) {
    // -f: stay in the foreground, so the pid we hold is the client's own.
    // -R: release the lease when stopped, so Wi-Fi off leaves no address or route.
    // -p: lets the next run of the app find a client this one left behind.
    std::vector<std::string> argv{
        "udhcpc", "-f", "-R", "-i", iface, "-p", dhcp_client_pidfile(iface)};
    if (!script.empty()) {
        argv.push_back("-s");
        argv.push_back(script);
    }
    return argv;
}

std::string dhcp_client_script() {
    const std::string root = app_get_install_root();
    const std::string script = root.empty() ? std::string() : root + "/bin/helix-udhcpc.sh";
    if (!script.empty() && ::access(script.c_str(), X_OK) == 0) {
        return script;
    }
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        spdlog::warn("[DhcpClient] No helix-udhcpc.sh in the install ({}); the DHCP client "
                     "uses BusyBox's default script, which puts Wi-Fi ahead of Ethernet",
                     script.empty() ? std::string("install root unknown") : script);
    }
    return {};
}

namespace {

std::vector<std::string> read_cmdline(const fs::path& path) {
    std::vector<std::string> argv;
    std::ifstream cmd(path, std::ios::binary);
    std::string arg;
    while (cmd.is_open() && std::getline(cmd, arg, '\0')) {
        argv.push_back(arg);
    }
    return argv;
}

} // namespace

pid_t orphan_client_pid(const std::string& proc_root, const std::string& pidfile,
                        const std::string& iface, const std::string& script) {
    std::ifstream in(pidfile);
    std::string text;
    if (!in.is_open() || !std::getline(in, text)) {
        return -1;
    }
    char* end = nullptr;
    errno = 0;
    const long pid = std::strtol(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || pid <= 0 || pid > 0x3fffffff) {
        return -1;
    }
    const auto argv = read_cmdline(fs::path(proc_root) / std::to_string(pid) / "cmdline");
    return argv == dhcp_client_argv(iface, script) ? static_cast<pid_t>(pid) : -1;
}

} // namespace detail

DhcpClientKeeper::Probes system_dhcp_probes() {
    DhcpClientKeeper::Probes probes;
    probes.client_serves = [](const std::string& iface) {
        return detail::dhcp_client_serves("/proc", "/sys", iface);
    };
    // The script is looked up when a client starts or stops, so a board that
    // never starts one never warns that it is missing.
    probes.start = [](const std::string& iface) -> pid_t {
        const std::vector<std::string> args =
            detail::dhcp_client_argv(iface, detail::dhcp_client_script());
        std::vector<const char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) {
            argv.push_back(a.c_str());
        }
        argv.push_back(nullptr);
        ChildOptions options;
        options.search_path = true;
        return helix::spawn_child(argv[0], argv.data(), nullptr, ChildIo{}, options);
    };
    probes.exited = [](pid_t pid) {
        int status = 0;
        const pid_t r = waitpid(pid, &status, WNOHANG);
        // ECHILD: reaped elsewhere (SIGCHLD ignored), so it is gone either way.
        return r == pid || (r < 0 && errno == ECHILD);
    };
    probes.stop_orphan = [](const std::string& iface) {
        const std::string script = detail::dhcp_client_script();
        const std::string pidfile = detail::dhcp_client_pidfile(iface);
        const pid_t pid = detail::orphan_client_pid("/proc", pidfile, iface, script);
        if (pid <= 0) {
            return;
        }
        // Not our child, so it cannot be reaped: wait for /proc to drop it.
        spdlog::info("[DhcpClient] Stopping the DHCP client an earlier run started (pid {})", pid);
        ::kill(pid, SIGTERM);
        const std::string proc_dir = "/proc/" + std::to_string(pid);
        for (int i = 0; i < 60; ++i) {
            std::error_code ec;
            if (!fs::exists(proc_dir, ec)) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (detail::orphan_client_pid("/proc", pidfile, iface, script) == pid) {
            ::kill(pid, SIGKILL);
        }
    };
    probes.renew = [](pid_t pid) { ::kill(pid, SIGUSR1); };
    probes.stop = [](pid_t pid) {
        const auto result = helix::terminate_and_reap(pid, std::chrono::steady_clock::now(),
                                                      std::chrono::milliseconds(3000),
                                                      std::chrono::milliseconds(50));
        spdlog::debug("[DhcpClient] pid {} stopped (reaped={} killed={})", pid, result.reaped,
                      result.killed);
    };
    return probes;
}

} // namespace helix::wifi
