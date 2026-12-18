// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace helix::wifi {

/**
 * @brief Starts a DHCP client for a Wi-Fi join when nothing else will
 *
 * On a board where no DHCP client follows a join that the firmware's own scripts
 * did not make (board::Info::app_starts_wifi_dhcp), a link that reaches COMPLETED
 * never gets an address unless the app asks for one. The backend reports each
 * joined status here; once per join, after a grace period that lets a firmware
 * script start its own client, the keeper looks for a DHCP client already serving
 * the interface and starts one only when there is none.
 *
 * The keeper stops only a client the app started, in this run or an earlier one
 * (found by its pidfile and exact command line), and only when the user ends
 * the join: a disconnect, forgetting the joined network, or Wi-Fi off. A link that drops on its own
 * keeps the client, which serves the next join on the same interface. Thread-safe: the backend
 * calls it from its event loop and from the control lane.
 */
class DhcpClientKeeper {
  public:
    using Clock = std::chrono::steady_clock;

    struct Probes {
        /// A DHCP client is already running for the interface.
        std::function<bool(const std::string& iface)> client_serves;
        /// Starts our client for the interface; its pid, or -1.
        std::function<pid_t(const std::string& iface)> start;
        /// True once our client @p pid has exited (and is reaped).
        std::function<bool(pid_t pid)> exited;
        /// Ends our client @p pid and reaps it.
        std::function<void(pid_t pid)> stop;
        /// Ends a client an earlier run of the app started for the interface,
        /// if one is still running.
        std::function<void(const std::string& iface)> stop_orphan;
        /// Asks our client @p pid to renew its lease, which reruns its script.
        std::function<void(pid_t pid)> renew;
    };

    enum class Outcome {
        Disabled,       ///< The board leaves DHCP to something else
        HasAddress,     ///< The join already has an address
        Waiting,        ///< Inside the grace period; ask again later
        AlreadyHandled, ///< This join was decided before
        OurClientRuns,  ///< The client we started earlier still serves the interface
        OtherClient,    ///< Someone else's DHCP client serves the interface
        Started,        ///< We started a client
        StartFailed,    ///< Starting one failed
    };

    /// How long after a join the keeper leaves the interface to a firmware script.
    static constexpr std::chrono::milliseconds kStartGrace{2000};

    DhcpClientKeeper(bool enabled, Probes probes,
                     std::chrono::milliseconds start_grace = kStartGrace);
    ~DhcpClientKeeper();

    DhcpClientKeeper(const DhcpClientKeeper&) = delete;
    DhcpClientKeeper& operator=(const DhcpClientKeeper&) = delete;

    /// A status read or event found the link joined on @p iface.
    Outcome on_joined(const std::string& iface, bool has_ipv4, Clock::time_point now);

    /// The link dropped: the next join is decided afresh. Our client keeps running.
    void on_link_lost();

    /// The user ended the join on @p iface (disconnect, forgetting the joined
    /// network, Wi-Fi off): stop our client, or one an earlier run of the app
    /// started there.
    void release(const std::string& iface);

    /// The carrier of every interface but ours, as other_carriers() reads it at
    /// @p now. While our client runs, a reading that differs from the one the
    /// last renew answered, and holds for kCarrierSettleReadings in a row, has the
    /// client renew, so its script ranks the Wi-Fi default route against links
    /// that came up or went down; at most one renew per kMinRenewGap, because a
    /// BusyBox renew already pending restarts discovery. True when it asked.
    bool on_other_carriers(const std::string& carriers, Clock::time_point now);

    static constexpr int kCarrierSettleReadings = 2;
    static constexpr std::chrono::seconds kMinRenewGap{10};

    /// The pid of the client we started and still own, or -1.
    pid_t client_pid() const;

    /// True when the next on_joined() would still decide this join; the backend
    /// re-asks after the grace period only while this holds.
    bool join_pending() const;

  private:
    void reap_locked();

    const bool enabled_;
    Probes probes_;
    const std::chrono::milliseconds start_grace_;
    mutable std::mutex mutex_;
    pid_t pid_ = -1;
    std::optional<std::string> carriers_; ///< The reading the last renew answered
    std::string pending_carriers_;
    int pending_readings_ = 0;
    std::optional<Clock::time_point> last_renew_;
    bool decided_ = false;
    std::optional<Clock::time_point> joined_at_;
};

namespace detail {

/// True when the process whose argv is @p argv is a DHCP client serving
/// @p iface. udhcpc counts when its -i (`-i wlan0`, `-iwlan0`, a cluster such as
/// `-fqi wlan0`, `--interface=wlan0`) names it, also run as `busybox udhcpc`;
/// dhclient when it names it as an interface argument; dhcpcd when it names it
/// or names none of @p known_ifaces, because a dhcpcd started without an
/// interface manages every one; systemd-networkd always counts.
bool argv_serves_iface(const std::vector<std::string>& argv, const std::string& iface,
                       const std::vector<std::string>& known_ifaces);

/// Scans @p proc_root (`/proc`) for a DHCP client serving @p iface; the interface
/// names come from `<sys_root>/class/net`.
bool dhcp_client_serves(const std::string& proc_root, const std::string& sys_root,
                        const std::string& iface);

/// `eth0=1 usb0=0`: the carrier of each interface in `<sys_root>/class/net` other
/// than @p own_iface and `lo`, sorted by name; an unreadable carrier reads 0.
std::string other_carriers(const std::string& sys_root, const std::string& own_iface);

/// Where the client the keeper starts for @p iface records its pid.
std::string dhcp_client_pidfile(const std::string& iface);

/// The argv the keeper starts: BusyBox udhcpc in the foreground (so its pid stays
/// ours), releasing the lease when it is stopped, recording its pid in
/// dhcp_client_pidfile(), and running @p script for its events (BusyBox's
/// default script when empty).
std::vector<std::string> dhcp_client_argv(const std::string& iface, const std::string& script);

/// The event script the app ships (scripts/helix-udhcpc.sh, installed as
/// `<install root>/bin/helix-udhcpc.sh`): it keeps a wired link's default route
/// and resolver lines in charge. "" when the install has none.
std::string dhcp_client_script();

/// The pid in @p pidfile when `<proc_root>/<pid>/cmdline` is exactly
/// dhcp_client_argv(@p iface, @p script): a client an earlier run of the app
/// started. -1 otherwise, so a recycled pid or someone else's udhcpc is never
/// signalled. A client started without the event script (an older build) never
/// matches and is left to run.
pid_t orphan_client_pid(const std::string& proc_root, const std::string& pidfile,
                        const std::string& iface, const std::string& script);

} // namespace detail

/// Probes against the live system: /proc and /sys, and udhcpc on PATH.
DhcpClientKeeper::Probes system_dhcp_probes();

} // namespace helix::wifi
