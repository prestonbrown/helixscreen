// SPDX-License-Identifier: GPL-3.0-or-later
#include "wifi_dhcp_client.h"

#include "system/child_process.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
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

void DhcpClientKeeper::release_locked() {
    decided_ = false;
    joined_at_.reset();
    reap_locked();
    if (pid_ <= 0) {
        return;
    }
    spdlog::info("[DhcpClient] Stopping our DHCP client (pid {})", pid_);
    if (probes_.stop) {
        probes_.stop(pid_);
    }
    pid_ = -1;
}

void DhcpClientKeeper::release() {
    std::lock_guard<std::mutex> lock(mutex_);
    release_locked();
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
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (a == iface || a == "-i" + iface || a == "--interface=" + iface) {
            return true;
        }
        if ((a == "-i" || a == "--interface") && i + 1 < argv.size() && argv[i + 1] == iface) {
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
    const std::string name = basename_of(argv[0]);
    if (name == "systemd-networkd") {
        return true;
    }
    if (name == "udhcpc" || name == "dhclient") {
        return names_iface(argv, iface);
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

std::vector<std::string> dhcp_client_argv(const std::string& iface) {
    // -f: stay in the foreground, so the pid we hold is the client's own.
    // -R: release the lease when stopped, so Wi-Fi off leaves no address or route.
    return {"udhcpc", "-f", "-R", "-i", iface};
}

} // namespace detail

DhcpClientKeeper::Probes system_dhcp_probes() {
    DhcpClientKeeper::Probes probes;
    probes.client_serves = [](const std::string& iface) {
        return detail::dhcp_client_serves("/proc", "/sys", iface);
    };
    probes.start = [](const std::string& iface) -> pid_t {
        const std::vector<std::string> args = detail::dhcp_client_argv(iface);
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
