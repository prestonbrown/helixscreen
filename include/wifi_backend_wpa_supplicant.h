// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "wifi_backend.h" // Base class
#include "wifi_dhcp_client.h"
#include "wifi_interface.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace helix::wifi::detail {
/// Locate an existing network id for @p ssid in a raw LIST_NETWORKS reply
/// ("network id / ssid / bssid / flags\n" header, then tab-separated
/// "id\tssid\tbssid\tflags" per line). Returns "" when @p ssid has no saved
/// entry (including when @p list_networks_reply is empty, e.g. the control
/// connection is down). Splitting is tab-only — SSIDs may contain spaces, and
/// splitting on generic whitespace would break "my home net" apart.
///
/// Used by connect_network() to reuse a saved entry instead of stacking a
/// fresh ADD_NETWORK on every connect attempt: a real user's wpa_supplicant
/// had reached network id 7 for a handful of networks, and duplicate
/// all-enabled entries give wpa_supplicant more candidates to roam between
/// after a reboot. Exposed for unit testing.
std::string find_network_id(const std::string& list_networks_reply, const std::string& ssid);

/// @p ssid as wpa_supplicant prints it in LIST_NETWORKS and STATUS: printable
/// ASCII as is, `"`, `\` and control characters backslash-escaped, any other
/// byte (a UTF-8 name's) as `\xNN`.
std::string wpa_ssid_text(const std::string& ssid);

/// The SSID bytes behind wpa_ssid_text()'s form, as SCAN_RESULTS and STATUS
/// print them: `\xNN`, `\\`, `\"`, `\e`, `\n`, `\r` and `\t` decoded. A backslash
/// starting no known escape is kept as is.
std::string wpa_ssid_from_text(const std::string& text);

/// An SSID as a SET_NETWORK value: quoted when every byte is printable ASCII
/// other than `"` and `\`, otherwise hex, so any SSID's bytes reach the
/// supplicant unchanged.
std::string wpa_ssid_value(const std::string& ssid);

/// @p ssid when it can be joined (1 to 32 bytes with no NUL, which the UI's C
/// strings would cut short; any other byte, since wpa_ssid_value() carries it),
/// "" otherwise (logged).
std::string validate_ssid(const std::string& ssid);

/// Character/length rules for a PSK spliced into a quoted wpa_supplicant
/// SET_NETWORK value: no double quote, backslash or control character, and
/// non-empty within 255 bytes. Pure predicate, no logging. SSIDs do not use it:
/// validate_ssid() bounds them and wpa_ssid_value() quotes or hex-encodes them.
/// Exposed for unit testing.
bool wpa_string_is_valid(const std::string& input);

/// wpa_string_is_valid() for the password a user just typed, logging which rule
/// failed (by @p field_name, never the value). Returns @p input unchanged on
/// success, "" on failure. Exposed for unit testing.
std::string validate_wpa_string(const std::string& input, const std::string& field_name);

/// Whether a SCAN_RESULTS ssid field names no network: empty, or only the
/// "\x00" escapes wpa_supplicant prints for a hidden network that broadcasts
/// its SSID as zero bytes. Exposed for unit testing.
bool is_hidden_scan_ssid(const std::string& ssid);

/// Every network id in a raw LIST_NETWORKS reply, in reply order.
std::vector<std::string> list_network_ids(const std::string& list_networks_reply);

/// Every network id in a raw LIST_NETWORKS reply whose SSID is @p ssid.
std::vector<std::string> find_network_ids(const std::string& list_networks_reply,
                                          const std::string& ssid);

/// Whether a raw LIST_NETWORKS reply shows what SELECT_NETWORK leaves behind:
/// some network enabled and at least one other `[DISABLED]`. Every network
/// disabled is the radio-off state, not this one, and `[TEMP-DISABLED]` is a
/// transient back-off that does not count.
bool networks_left_selected(const std::string& list_networks_reply);

/// The network id a monitor event names: CTRL-EVENT-CONNECTED's
/// "[id=3 id_str=]" or CTRL-EVENT-SSID-TEMP-DISABLED's " id=3 ", "" when the
/// line carries none.
std::string event_network_id(const std::string& event);

/// The network id a STATUS reply says is joined (`wpa_state=COMPLETED` with
/// `id=N`), "" when none is.
std::string status_joined_network_id(const std::string& status_reply);

/// The SSID bytes of the joined network in a STATUS reply, "" when none is.
std::string status_joined_ssid(const std::string& status_reply);

/// The priority that puts @p id strictly above every other network in
/// @p priorities (id, priority), or nullopt when it already is. wpa_supplicant
/// tries the highest priority group first, so the network the user picked last
/// wins whenever it is in range and the others remain fallbacks.
std::optional<int> priority_to_lead(const std::vector<std::pair<std::string, int>>& priorities,
                                    const std::string& id);
} // namespace helix::wifi::detail

#ifndef __APPLE__
// Linux Implementation: Full wpa_supplicant integration

#include "hv/EventLoop.h"
#include "hv/EventLoopThread.h"
#include "hv/hloop.h"
#include "wifi_wpa_ctrl_io.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <utility>

// Forward declaration - avoid including wpa_ctrl.h in header
struct wpa_ctrl;

namespace helix::wifi::detail {
// Parse a wpa_supplicant config file's `ctrl_interface=` directive and return
// the control-socket directory it points to ("" if absent, unreadable, or not
// an absolute path). Exposed for unit testing; used by the /proc cmdline scan
// to honour `wpa_supplicant -c <conf>` launches whose ctrl_interface lives in
// the config file rather than on the command line.
std::string read_ctrl_interface_from_conf(const std::string& conf_path);

/// True if @p config_contents declares a `network={...}` block whose `ssid=`
/// matches @p ssid. Used to confirm a SAVE_CONFIG actually landed on disk.
/// Exposed for unit testing.
bool wpa_config_has_network(const std::string& config_contents, const std::string& ssid);

enum class SavePersistence {
    Persisted,    ///< Credentials are on disk; they will survive a reboot.
    NotPersisted, ///< They are not. The user's WiFi dies at the next power-off.
};

/// Decide whether a SAVE_CONFIG actually persisted @p ssid.
///
/// An "OK" reply is NOT proof. The Snapmaker U1's wpa_supplicant answers OK to
/// SAVE_CONFIG and never writes the file — device-verified 2026-07-29: reply
/// "OK", config mtime unchanged, zero `network={` blocks, path provably
/// writable. Trusting the reply is why WiFi there dies on every power-off.
/// Only the config file's actual contents settle it.
///
/// @param save_reply       Raw SAVE_CONFIG reply ("OK\n", "FAIL\n", …).
/// @param config_contents  The wpa config file re-read AFTER the save.
/// @param ssid             The SSID that was supposed to be written.
SavePersistence classify_save_result(const std::string& save_reply,
                                     const std::string& config_contents, const std::string& ssid);

enum class RemovalPersistence {
    Verified,     ///< Read the config; the SSID is gone. Survives a reboot.
    StillListed,  ///< Read the config; the SSID is still there. It comes back.
    Unverifiable, ///< No config path, or we could not read it. Unknown.
};

/// Decide whether a REMOVE_NETWORK + SAVE_CONFIG actually removed @p ssid.
///
/// The mirror image of classify_save_result(): a forget wants the SSID ABSENT.
/// The reason this is not merely "is the SSID in the contents" is
/// @p conf_readable — an unreadable config yields empty contents, which looks
/// identical to "successfully removed" and is not. That conflation reported a
/// verified removal on every forget on an AD5X whose vendor config the app
/// cannot open, while the network reappeared at the next boot (bundles
/// TAU4PW4H / 865DXBQ7).
///
/// @param conf_path_known  A `-c <conf>` path was resolved for the daemon.
/// @param conf_readable    That file was opened and read to completion.
/// @param conf_contents    The config re-read AFTER the save.
/// @param ssid             The SSID that was supposed to be removed.
RemovalPersistence classify_removal_result(bool conf_path_known, bool conf_readable,
                                           const std::string& conf_contents,
                                           const std::string& ssid);

enum class ScanTrigger {
    Started,     ///< A fresh scan is underway.
    AlreadyBusy, ///< One was already in flight; its results still arrive.
    NoReply,     ///< The control socket gave us nothing.
    Failed,      ///< wpa_supplicant refused.
};

/// Classify a wpa_supplicant `SCAN` reply.
///
/// AlreadyBusy exists because "FAIL-BUSY" is not a failure: wpa_supplicant is
/// already scanning and will still emit SCAN_COMPLETE, so there is nothing for
/// the caller to recover from and nothing to tell the user. Lumping it in with
/// FAIL booked a phantom failure in the scheduler and, whenever the link
/// happened to be down at that instant, raised "WiFi scan failed. Try again."
/// over a healthy radio.
ScanTrigger classify_scan_reply(const std::string& reply);

enum class CtrlRequestOutcome {
    Reply,    ///< wpa_ctrl_fd_request() returned a reply datagram.
    TimedOut, ///< No reply within wpa_ctrl's 10 s; the daemon may still answer late.
    Failed,   ///< send/select/recv error; nothing is left in flight.
    PeerGone, ///< The send was refused: the daemon's socket is gone. It never got the request.
};

/// Classify a wpa_ctrl_fd_request() return code (0, -2 timeout,
/// kWpaCtrlNotSent, -1 or other errors) and the errno it left (@p err).
///
/// wpa_ctrl has no request ids: a request takes the first non-event datagram
/// on the socket as its reply. A TimedOut request leaves its reply owed, and
/// when the daemon sends it late it lands in front of the next request's
/// answer, which then reads the stale datagram as its own. One timeout makes
/// every later command read the previous command's reply (#2066: SCAN
/// "failing" with a STATUS dump, RSSI=-48, wpa_state=SCANNING). The caller
/// must retire a connection whose request TimedOut.
///
/// A datagram socket stays connected to the socket it was opened on. When
/// wpa_supplicant exits or restarts, that socket is gone and every send on the
/// old connection is refused (ECONNREFUSED once, ENOTCONN after). Such a
/// request was never sent, so the caller can reopen and send it again.
CtrlRequestOutcome classify_ctrl_request(int wpa_ctrl_rc, int err = 0);

/// Whether @p cmd names a network by id (SET_NETWORK 3 ..., REMOVE_NETWORK 3).
/// Ids are the daemon's own: a restarted wpa_supplicant numbers its networks
/// afresh, so such a command must never be resent to it.
bool ctrl_command_names_network(const std::string& cmd);

/// Whether a send error means the daemon's control socket is gone
/// (ECONNREFUSED, ENOTCONN, ENOENT, EPIPE, ECONNRESET, EDESTADDRREQ).
bool ctrl_peer_gone(int err);
} // namespace helix::wifi::detail

/**
 * @brief wpa_supplicant backend using libhv async event loop
 *
 * Provides asynchronous communication with wpa_supplicant daemon via
 * Unix socket control interface. Uses libhv's EventLoopThread for
 * non-blocking socket I/O.
 *
 * Architecture:
 * - Inherits privately from hv::EventLoopThread for async I/O
 * - Dual wpa_ctrl connections: control (commands) + monitor (events)
 * - Event callbacks broadcast to registered handlers
 * - Commands sent synchronously via wifi::wpa_ctrl_fd_request()
 *
 * Usage:
 * @code
 *   WifiBackendWpaSupplicant backend;
 *   backend.register_callback("scan", [](const std::string& event) {
 *       // Handle scan complete events
 *   });
 *   backend.start();  // Connects to wpa_supplicant, starts event loop
 *   std::string result = backend.send_command("SCAN");
 *   backend.stop();   // Clean shutdown
 * @endcode
 */
class WifiBackendWpaSupplicant : public WifiBackend, private hv::EventLoopThread {
  public:
    /**
     * @brief Construct WiFi backend
     *
     * Does NOT connect to wpa_supplicant. Call start() to initialize.
     *
     * @param scan_watchdog_ms Upper bound from an accepted SCAN to the
     *                         SCAN_COMPLETE event (default 15 s) — enforcing
     *                         the completion obligation every backend owes on
     *                         a successful trigger_scan() (the contract is
     *                         stated on WifiBackend::trigger_scan). Injectable
     *                         so tests can shrink the bound.
     */
    explicit WifiBackendWpaSupplicant(int scan_watchdog_ms = 15000,
                                      int join_watchdog_ms = kJoinWatchdogMs,
                                      int auth_fail_resolve_ms = kAuthFailResolveMs,
                                      int monitor_check_ms = kMonitorCheckMs);

    /// How often the event monitor checks that wpa_supplicant is still the one
    /// it attached to, and retries the attach while it is gone. wpa_cli pings
    /// its daemon at the same interval.
    static constexpr int kMonitorCheckMs = 5000;

    /// How long a join may leave the other saved networks disabled before the
    /// backend gives up on it and re-enables them: past WiFiManager's 45 s
    /// connect watchdog, so the UI has reported the outcome first.
    static constexpr int kJoinWatchdogMs = 60000;
    /// How long after a rejected key the join is given up: past WiFiManager's
    /// 4 s auth grace, which a CONNECTED after a transient WRONG_KEY ends (#1050).
    static constexpr int kAuthFailResolveMs = 5000;

    /// Runs just before a resolved join re-enables the other networks. Test
    /// seam for a second join landing in that gap.
    void set_before_enable_others_for_test(std::function<void()> hook) {
        before_enable_others_for_test_ = std::move(hook);
    }
    /// Runs in connect_network() between the new entry's last SET_NETWORK and
    /// its SELECT. Test seam for work that lands while a join is being built.
    void set_before_select_for_test(std::function<void()> hook) {
        before_select_for_test_ = std::move(hook);
    }
    /// How long a command waits for its reply (wpa_ctrl's 10 s by default).
    void set_ctrl_reply_timeout_for_test(int timeout_ms) {
        ctrl_reply_timeout_ms_ = timeout_ms;
    }

    /**
     * @brief The wpa_supplicant control-socket directory in use, "" when none.
     *
     * The first candidate directory ($HELIX_WPA_SOCKET_DIR, the running
     * daemon's -O / ctrl_interface, then the standard locations) holding a
     * non-p2p control socket. The same search start() connects through, so a
     * non-empty answer means this backend has a supplicant to drive.
     */
    static std::string control_directory();

    /**
     * @brief A wpa_supplicant is running and one of its control sockets accepts a client.
     *
     * Needs a wpa_supplicant process in proc_root() AND a control socket in
     * control_directory() that a wpa_ctrl client can open. The open is a local
     * connect, so a socket file left behind by a dead daemon fails it at once
     * (ECONNREFUSED); nothing here waits on the daemon to reply.
     */
    static bool supplicant_accepting();

    /// The process table the WiFi layer scans: $HELIX_WPA_PROC_ROOT (the test
    /// seam) when set and non-empty, else "/proc".
    static std::string proc_root();

    /**
     * @brief Destructor - ensures clean shutdown
     */
    ~WifiBackendWpaSupplicant();

    // WifiBackend Interface Implementation

    /**
     * @brief Initialize and start wpa_supplicant backend
     *
     * Discovers wpa_supplicant socket, establishes dual connections
     * (control + monitor), and starts libhv event loop thread.
     *
     * @return true if initialization succeeded
     */
    WiFiError start() override;

    /**
     * @brief Non-blocking start — runs start() on a worker thread and
     * fires "READY" or "INIT_FAILED" events on completion.
     */
    void start_async() override;

    /**
     * @brief Stop wpa_supplicant backend
     *
     * Blocks until event loop thread terminates.
     */
    void stop() override;

    /**
     * @brief Check if backend is running
     *
     * @return true if event loop is active
     */
    bool is_running() const override;

    /**
     * @brief Send synchronous command to wpa_supplicant
     *
     * Blocks until response received or timeout (usually <100ms).
     *
     * Common commands:
     * - "SCAN" - Trigger network scan
     * - "SCAN_RESULTS" - Get scan results (tab-separated format)
     * - "ADD_NETWORK" - Add network configuration (returns network ID)
     * - "SET_NETWORK <id> ssid \"<ssid>\"" - Set network SSID
     * - "SET_NETWORK <id> psk \"<password>\"" - Set WPA password
     * - "ENABLE_NETWORK <id>" - Connect to network
     * - "STATUS" - Get connection status
     *
     * @param cmd Command string (see wpa_supplicant control interface docs)
     * @return Response string (may contain newlines), or empty on error
     */
    std::string send_command(const std::string& cmd);

    // Clean Abstraction API - Hides wpa_supplicant ugliness

    WiFiError trigger_scan() override;
    WiFiError get_scan_results(std::vector<WiFiNetwork>& networks) override;
    WiFiError connect_network(const std::string& ssid, const std::string& password,
                              bool is_hidden) override;
    WiFiError connect_saved_network(const std::string& ssid) override;
    WiFiError disconnect_network() override;
    ConnectionStatus get_status() override;
    /// The kernel's address notifications: get_status() reads live state, so
    /// a re-read after one finds the address DHCP just assigned.
    std::unique_ptr<helix::net::LinkEvents> open_address_events() override {
        return helix::net::open_kernel_link_events();
    }
    bool supports_5ghz() const override;
    WiFiError set_radio_enabled(bool on) override;
    bool is_radio_enabled() const override;
    WiFiError forget_network(const std::string& ssid) override;
    bool supports_forget() const override {
        return true;
    }
    /// wpa_supplicant sets the country itself, so the only requirement is a
    /// live control connection.
    bool supports_country() const override {
        return is_running();
    }
    WiFiError get_country(std::string& code) override;
    WiFiError set_country(const std::string& code) override;

  private:
    // System Validation and Permission Checking

    /**
     * @brief Check system prerequisites before starting backend
     *
     * Performs comprehensive validation:
     * - WiFi hardware detection
     * - wpa_supplicant socket availability
     * - Permission checking for socket access
     * - RF-kill status validation
     *
     * @return WiFiError with detailed status
     */
    WiFiError check_system_prerequisites();

    /**
     * @brief Check if user has permission to access wpa_supplicant sockets
     *
     * @param socket_path Path to test socket access
     * @return WiFiError indicating permission status
     */
    static WiFiError check_socket_permissions(const std::string& socket_path);

    /**
     * @brief Detect WiFi hardware interfaces
     *
     * @return WiFiError with hardware status
     */
    WiFiError check_wifi_hardware();

    // wpa_supplicant Communication

    /**
     * @brief Initialize wpa_supplicant connection (runs in event loop thread)
     *
     * Called by start() in the context of the libhv event loop thread.
     * Discovers socket, opens connections, registers I/O callbacks.
     */
    void init_wpa();

    /**
     * @brief Cleanup wpa_supplicant connections
     *
     * Closes both control and monitor connections, detaches from events.
     * Called from destructor to prevent resource leaks.
     */
    void cleanup_wpa();

    /**
     * @brief Handle incoming wpa_supplicant events
     *
     * Broadcasts event to all registered callbacks.
     *
     * @param data Raw event data from wpa_supplicant
     * @param len Length of event data in bytes
     */
    void handle_wpa_events(void* data, int len);
    /// LOOP THREAD. The link is up: our DHCP client if needed, and CONNECTED
    /// to the manager with the joined network's name.
    void report_connected();

    /**
     * @brief Static trampoline for C callback compatibility
     *
     * libhv uses C-style function pointers for I/O callbacks.
     * This static method extracts the instance pointer from hio_context()
     * and forwards to the member function handle_wpa_events().
     *
     * @param io libhv I/O handle
     * @param data Event data buffer
     * @param readbyte Number of bytes read
     */
    static void _handle_wpa_events(hio_t* io, void* data, int readbyte);

    // Helper methods for clean API (encapsulate wpa_supplicant ugliness)
    std::vector<WiFiNetwork> parse_scan_results(const std::string& raw);
    std::vector<std::string> split_by_tabs(const std::string& str);
    int dbm_to_percentage(int dbm);
    std::string detect_security_type(const std::string& flags, bool& is_secured);

    /**
     * @brief Re-read the wpa_supplicant config file after a SAVE_CONFIG
     *
     * Shared by connect_network() and forget_network() — both issue
     * SAVE_CONFIG and then need the config path plus its just-written
     * contents to judge whether the write actually reached disk (a reply of
     * "OK" is not proof; see classify_save_result()).
     *
     * `readable` is what separates "read the file, the SSID is not in it" from
     * "never got to look". Both arrive here as empty contents, and conflating
     * them let forget_network() report a removal it had not verified on the
     * reporter's AD5X, whose config the app cannot open at all (bundles
     * TAU4PW4H / 865DXBQ7: the same session logged "Removal verified on disk"
     * and "did not record this network" about the same path).
     */
    struct WpaConfSnapshot {
        std::string path;      ///< "" when the -c path could not be resolved
        std::string contents;  ///< Empty when unresolved OR unreadable
        bool readable = false; ///< The file was opened and read to completion
    };
    WpaConfSnapshot read_wpa_conf_after_save();

    /**
     * @brief Mirror @p conf_path onto its remembered persistent target, if any
     *
     * A no-op unless @p conf_path lives on volatile storage AND
     * remember_persistent_target() captured a durable target for it at
     * startup (see wifi_saved_config.h). Shared by connect_network() (mirrors
     * a newly-written credential) and forget_network() (mirrors a removal) —
     * whichever side just confirmed the on-disk config matches what it
     * expected calls this to propagate that state onto the durable copy.
     */
    void mirror_if_volatile(const std::string& conf_path);

    /**
     * @brief Check if the libhv event loop thread is active
     *
     * Distinct from is_running() which checks if WiFi is logically enabled.
     * The thread may be active but WiFi disabled (after stop()).
     */
    bool event_loop_active() const {
        return const_cast<WifiBackendWpaSupplicant*>(this)->hv::EventLoopThread::isRunning();
    }

    /**
     * @brief Map raw wpa_supplicant event to callback name
     *
     * Parses the event string to determine which callback should handle it.
     * Returns empty string for informational events that don't need handling.
     *
     * @param event Raw wpa_supplicant event string
     * @return Callback name ("SCAN_COMPLETE", "CONNECTED", etc.) or empty string
     */
    std::string map_event_to_callback(const std::string& event);

    // 5GHz support: resolved once during init from the radio's frequency
    // list, and raised by any scan that sees a 5 GHz network
    std::atomic<bool> supports_5ghz_cached_{false};
    std::atomic<bool> supports_5ghz_resolved_{false};

    void resolve_5ghz_support();

    struct wpa_ctrl* conn;     ///< Control connection for sending commands
    struct wpa_ctrl* mon_conn; ///< Monitor connection for receiving events (FIXED LEAK)
    hio_t* mon_io_{nullptr};   ///< libhv I/O handle for monitor socket (must cleanup on re-init)

    // Thread safety
    std::mutex cmd_mutex_; ///< Protects conn from concurrent send_command() calls

    /// Control socket path and client dir conn was opened with, so a timed-out
    /// connection can be replaced. Guarded by cmd_mutex_.
    std::string ctrl_socket_path_;
    std::string ctrl_client_dir_;

    /// Swap conn for a fresh connection after a request timed out. Each
    /// connection binds its own client address and closing one unlinks it, so
    /// the late reply wpa_supplicant still owes has nowhere to land. Keeps the
    /// old connection when no new one can be opened, and returns whether it
    /// swapped. @p new_daemon, when given, says whether the socket it reached
    /// is a different one from the last connection's. Caller holds cmd_mutex_.
    bool reopen_ctrl_locked(bool* new_daemon = nullptr);

    /// Which socket file a control connection was opened on. Every bind makes
    /// a new file, so a daemon that restarted answers on a different one: the
    /// inode, and the change time where a filesystem reuses inodes.
    struct SocketIdentity {
        uint64_t dev = 0;
        uint64_t ino = 0;
        int64_t ctime_sec = 0;
        int64_t ctime_nsec = 0;
        bool operator==(const SocketIdentity& o) const {
            return dev == o.dev && ino == o.ino && ctime_sec == o.ctime_sec &&
                   ctime_nsec == o.ctime_nsec;
        }
    };
    /// nullopt when the file cannot be read: the caller treats that as a new daemon.
    static std::optional<SocketIdentity> socket_identity(const std::string& path);
    /// The socket file conn was opened on. Guarded by cmd_mutex_.
    std::optional<SocketIdentity> ctrl_identity_;
    /// Bumped each time conn is replaced after a refusal: a new daemon, which
    /// numbers its networks afresh. Guarded by cmd_mutex_.
    uint64_t ctrl_epoch_{0};

    /// A command sequence that uses network ids (or saves the config). The ids
    /// it holds were learned in one ctrl_epoch_: its first reply's, or the one
    /// given. Once the epoch moves on, its id-bearing commands and SAVE_CONFIG
    /// fail without reaching the new daemon. Scopes nest per thread.
    struct IdScope {
        explicit IdScope(WifiBackendWpaSupplicant& owner,
                         std::optional<uint64_t> ids_epoch = std::nullopt);
        ~IdScope();
        IdScope(const IdScope&) = delete;
        IdScope& operator=(const IdScope&) = delete;

        WifiBackendWpaSupplicant& backend;
        std::optional<uint64_t> epoch;
        IdScope* outer;
    };
    static thread_local IdScope* t_id_scope_;
    /// The innermost IdScope of this backend on the calling thread, or null.
    IdScope* id_scope();

    /// A refused send has been logged and no reply has come since: further
    /// refusals log at debug until the daemon answers again. Guarded by cmd_mutex_.
    bool ctrl_lost_logged_{false};

    /// Serializes start(): the boot-time start_async() worker and a radio-on
    /// bringup from WiFiManager can both call it.
    std::mutex start_mutex_;

    // Change detection for status logging (reduces log noise)
    ConnectionStatus last_logged_status_; ///< Previous status for change detection

    // Init synchronization - ensures init_wpa() completes before start() returns
    std::mutex init_mutex_;
    std::condition_variable init_cv_;
    // init_complete_: an init *attempt* finished (success OR failure). Used only
    // to wake start()'s condition-variable wait — NOT a "backend is usable" flag.
    std::atomic<bool> init_complete_{false};

    // Scan-completion obligation (prestonbrown/helixscreen#1407): a success
    // return from trigger_scan() owes the manager an eventual SCAN_COMPLETE
    // (the contract on WifiBackend::trigger_scan). wpa_supplicant delivers it
    // as an unsolicited CTRL-EVENT-SCAN-RESULTS on the monitor connection —
    // but a ctrl/monitor socket death mid-scan (or a FAIL-BUSY reply riding
    // an in-flight scan that never completes) strands the promise with
    // nothing left that can deliver it, and the manager's scan scheduler
    // latches for the rest of the session. The watchdog bounds the wait and
    // resolves the obligation from whatever results the daemon still holds.
    static constexpr hv::TimerID kNoTimer{0};
    hv::TimerID scan_watchdog_timer_{kNoTimer}; ///< loop-thread only
    std::atomic<bool> scan_pending_{false};
    const int scan_watchdog_ms_;

    /// LOOP THREAD. Arms the one-shot watchdog for an outstanding scan.
    void arm_scan_watchdog();

    /// LOOP THREAD. Disarms the watchdog and clears the pending flag WITHOUT
    /// dispatching — callers that owe an event dispatch it themselves, and on
    /// teardown nothing is dispatched (the manager owns the latch at the stop
    /// boundary; see WifiBackend::trigger_scan's contract, #1405).
    void resolve_scan();

    // A join in flight. SELECT_NETWORK disables every other saved network so
    // the supplicant cannot settle on one of them mid-join. A join with a typed
    // password runs on an entry of its own: the saved entry for the same SSID
    // keeps its key until the new one is proven, so a mistyped password never
    // replaces a working one, and nothing reaches disk or HelixScreen's store
    // until the join succeeds. Resolution: CTRL-EVENT-CONNECTED for the joined
    // id (success), a rejected key (after auth_fail_resolve_ms_), a user
    // disconnect, or the join watchdog.
    struct Credentials {
        std::string ssid;
        std::string password;
    };
    struct PendingJoin {
        std::string id;       ///< the entry being joined
        std::string ssid;     ///< its SSID bytes
        std::string password; ///< for HelixScreen's store when the config does not persist
        std::string replaces; ///< saved entry for the same SSID, removed on success
        bool added = false;   ///< id was added for this join, so failure removes it
        std::string id_str;   ///< the replaced entry's id_str, restored on success
        /// Joined credentials an older join's finish left to this one to persist:
        /// it skipped its save because this join was in flight.
        std::vector<Credentials> carried;
        uint64_t generation = 0;
        uint64_t epoch = 0; ///< ctrl_epoch_ of the daemon that gave out id
    };
    /// id_str of an entry a join added and has not proven yet. An entry still
    /// marked at start belongs to a join that never finished and is removed.
    static constexpr const char* kUnprovenIdStr = "helix-pending";
    std::mutex join_mutex_;
    std::optional<PendingJoin> pending_join_;   ///< guarded by join_mutex_
    uint64_t join_generation_{0};               ///< guarded by join_mutex_
    hv::TimerID join_watchdog_timer_{kNoTimer}; ///< loop-thread only
    uint64_t auth_fail_armed_generation_{0};    ///< loop-thread only
    const int join_watchdog_ms_;
    const int auth_fail_resolve_ms_;
    std::function<void()> before_enable_others_for_test_;
    std::function<void()> before_select_for_test_;
    std::atomic<int> ctrl_reply_timeout_ms_{helix::wifi::kWpaCtrlReplyTimeoutMs};
    /// connect_network() calls between their first command and the SELECT that
    /// records the join: their entry is marked unproven but is no join's yet.
    std::atomic<int> joins_building_{0};

    // Event monitor recovery (#2380). A UNIX datagram socket reports no hangup:
    // the monitor connection outlives a wpa_supplicant restart, attached to a
    // socket nothing reads, and its events stop for good. The check timer pings
    // the daemon on it (a send to a dead socket is refused at once), and while
    // the monitor is down retries the attach. CTRL-EVENT-TERMINATING and a
    // refused command both bring the check forward.
    const int monitor_check_ms_;
    hv::TimerID monitor_timer_{kNoTimer}; ///< loop-thread only
    bool monitor_lost_{false};            ///< loop-thread only
    /// ctrl_epoch_ of the daemon the monitor is attached to. A join whose ids
    /// are newer belongs to a daemon the control connection already reached,
    /// not to the one the monitor lost. Loop-thread only.
    uint64_t monitor_epoch_{0};
    /// LOOP THREAD. Records the current ctrl_epoch_ as the monitor's.
    void note_monitor_epoch();
    std::atomic<bool> monitor_check_queued_{false};

    enum class MonitorAttach { Attached, Aborted, Failed };
    /// LOOP THREAD. Opens the monitor connection on @p socket_path, ATTACHes it
    /// and registers it with the loop. On anything but Attached, mon_conn and
    /// mon_io_ are left null and @p why says what failed.
    MonitorAttach attach_monitor(const std::string& socket_path, const char* cli_dir,
                                 int attach_timeout_ms, std::string& why);
    /// LOOP THREAD. Stops and closes the monitor connection; DETACHes it first
    /// only when @p detach (a daemon that is gone cannot answer).
    void close_monitor(bool detach);
    /// LOOP THREAD. One monitor check: ping the daemon, and on a refusal (or
    /// while the monitor is down) reattach and resynchronize.
    void check_monitor();
    /// Any thread. Runs check_monitor() on the loop soon; one at a time.
    void request_monitor_check();
    /// LOOP THREAD. What a freshly attached daemon needs: the interface it
    /// serves, its 5 GHz support, and saved networks a join left behind.
    void sync_with_daemon();
    /// LOOP THREAD. The daemon this backend attached to is gone: mark the
    /// monitor lost (check_monitor() closes it) and fail a join in flight (its
    /// network ids died with it). Safe inside the monitor's read callback.
    void on_supplicant_lost(const char* why);

    /// SELECT_NETWORK @p join's id and record it as the join in flight, as one
    /// step under join_mutex_. A join it supersedes loses its added entry and
    /// hands over what it carried. Returns SELECT_NETWORK's reply.
    std::string select_and_track(PendingJoin join);
    /// LOOP THREAD. (Re)arms the watchdog that fails join @p generation.
    void arm_join_watchdog(uint64_t generation, int timeout_ms);
    /// Clears and returns the join in flight; nullopt when there is none, or
    /// when @p generation is given and a newer join replaced it.
    std::optional<PendingJoin> take_pending_join(std::optional<uint64_t> generation = std::nullopt);
    /// LOOP THREAD. A CTRL-EVENT-CONNECTED: finishes the join it completes.
    void on_connected_event(const std::string& event);
    /// LOOP THREAD. A rejected key for the join in flight: fails it soon.
    void on_auth_failed_event(const std::string& event);
    /// Ends @p join: on success the proven entry replaces the old one and
    /// leads the priority, on failure an added entry is removed; then the
    /// others are re-enabled and the config saved, with @p join's credentials
    /// persisted only when it joined.
    void finish_join(const PendingJoin& join, bool joined);
    /// ENABLE_NETWORK all, unless a join is in flight: then @p to_persist is
    /// carried to it and nothing is re-enabled (its own finish does both, and
    /// saving now would write its SELECT state). Returns whether it re-enabled.
    bool enable_others_unless_superseded(const std::vector<Credentials>& to_persist);
    /// Verifies joined credentials reached the config, mirroring a volatile
    /// file, else records them in HelixScreen's own store.
    void persist_credentials(const Credentials& cred, const std::string& save_result,
                             const WpaConfSnapshot& conf);
    /// Copies the non-secret settings of saved entry @p from onto @p to, so a
    /// new key keeps the network's security type; key_mgmt only when @p keyed
    /// and it names a key type. Returns @p from's id_str ("" when it has none
    /// or it is the unproven marker).
    std::string copy_entry_settings(const std::string& from, const std::string& to, bool keyed);
    /// Whether @p id_str (as GET_NETWORK prints it) is the unproven marker.
    static bool is_unproven_id_str(const std::string& id_str);
    /// The saved entry for @p ssid: never the join in flight's added entry nor
    /// any entry still marked unproven. "" when there is none.
    std::string saved_entry_id(const std::string& list_networks_reply, const std::string& ssid);
    /// Saves @p join's carried credentials (SAVE_CONFIG, then the store
    /// fallback); nothing when it carries none.
    void persist_carried(const PendingJoin& join);
    /// Removes every entry still marked kUnprovenIdStr, except one a live join
    /// owns: the join in flight's, and any while a join is being built.
    /// Returns whether any was removed.
    bool remove_unproven_entries(const std::string& list_networks_reply);
    /// Network @p id's priority (0 when unset or unreadable).
    int network_priority(const std::string& id);
    // init_succeeded_: init_wpa() ran to completion with live control + monitor
    // connections. This is the real "backend is up" signal — is_running(),
    // is_enabled(), and the start()/start_async() retry guards key off it so a
    // failed init (e.g. a fresh-boot race where wpa_supplicant's control socket
    // isn't up yet) does not read as "running" and does not block a later retry.
    std::atomic<bool> init_succeeded_{false};

    // Resolved WiFi interface identity (netdev, ctrl socket, conf path, daemon
    // pid, rfkill node) — computed once in init_wpa() via
    // resolve_and_store_interface(). std::nullopt means resolution was
    // inconclusive; callers fall back to legacy first-match detection.
    mutable std::mutex iface_mutex_;
    std::optional<helix::wifi::WifiInterface> iface_;

    /// Resolve the managed interface and store it. Runs on the event loop
    /// thread during init_wpa(), after the control connection is live.
    void resolve_and_store_interface();

    /// Re-add any network in HelixScreen's own store (helix::wifi::store)
    /// that is missing from wpa_supplicant's LIST_NETWORKS, then re-issue
    /// SAVE_CONFIG. Runs on the event loop thread during init_wpa(), after
    /// interface resolution — the same thread connect_network() already does
    /// blocking send_command() I/O on.
    ///
    /// This is the other half of the fix for credentials that SAVE_CONFIG
    /// claims to persist but does not: connect_network() records every
    /// successful connect in the store regardless of what happened to the
    /// vendor's own config file, and this reconciliation restores them into
    /// wpa_supplicant on the next boot even when the underlying persistence
    /// problem (wrong daemon verified, or a write that lands somewhere
    /// non-durable) was never diagnosed.
    void reconcile_saved_networks();

  public:
    /// Replace the kernel address lookup get_status() falls back on when
    /// STATUS carries no ip_address. Call before start().
    void set_ipv4_lookup_for_test(std::function<std::string(const std::string&)> lookup) {
        ipv4_lookup_ = std::move(lookup);
    }

    /// Replace the DHCP keeper (and its system probes). Before start().
    void set_dhcp_keeper_for_test(std::unique_ptr<helix::wifi::DhcpClientKeeper> keeper) {
        dhcp_ = std::move(keeper);
    }

    /// The resolved interface, or nullopt when resolution was inconclusive and
    /// callers must fall back to legacy first-match behaviour.
    std::optional<helix::wifi::WifiInterface> resolved_interface() const override;

    bool reports_frequency() const override {
        return true;
    }

  private:
    /// Routable IPv4 the kernel holds on a netdev, "" when none.
    std::function<std::string(const std::string&)> ipv4_lookup_;

    /// The joined interface's IPv4 address, through the test seam when set.
    std::string lookup_ipv4(const std::string& netdev) const;

    /// Starts a DHCP client for a join that nothing else serves, on boards whose
    /// firmware leaves that to us (wifi_dhcp_client.h). Never null.
    std::unique_ptr<helix::wifi::DhcpClientKeeper> dhcp_;
    /// Between a CONNECTED event and the next DISCONNECTED or user teardown.
    std::atomic<bool> link_joined_{false};
    /// Loop thread: after a CONNECTED event, asks the keeper once the grace is over.
    void check_dhcp_after_join();
    /// Loop thread: while our DHCP client runs, reads the other interfaces'
    /// carrier every kCarrierPollMs (a few sysfs reads) and hands it to the
    /// keeper, which has the client renew when one changed. An unplugged cable
    /// raises no event the client itself would see.
    void watch_other_carriers();
    static constexpr int kCarrierPollMs = 1000;
    hv::TimerID carrier_timer_{kNoTimer}; ///< loop-thread only
    /// The user ended the join: forget the link and stop our DHCP client.
    void end_join_by_user();

    // Last state requested via set_radio_enabled(). Defaults to true (radio on).
    std::atomic<bool> radio_enabled_{true};

    /// Write "0"/"1" to the resolved rfkill node's `soft` attribute.
    /// @return false when there is no node or the write failed (not fatal —
    ///         DISCONNECT + DISABLE_NETWORK already stopped association).
    bool set_rfkill_soft_block(bool blocked);

    // Shutdown coordination - prevents use-after-free when start() times out
    // (GitHub issue #8: thread still in wpa_ctrl_attach when destructor runs)
    std::atomic<bool> shutdown_requested_{false};

    // Async init worker (used by start_async())
    std::thread async_init_thread_;
    std::atomic<bool> async_init_in_progress_{false};
};

#endif // __APPLE__
