// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ipv4_config_system.h"
#include "wifi_backend.h"

#ifndef __APPLE__
// Linux Implementation: NetworkManager fallback via nmcli

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

/**
 * @brief NetworkManager WiFi backend using nmcli command-line interface
 *
 * Provides WiFi functionality on systems where NetworkManager manages WiFi
 * (e.g., MainsailOS on Raspberry Pi) and wpa_supplicant has no user-accessible
 * control socket. Uses `nmcli --terse` for stable, machine-parseable output.
 *
 * Architecture:
 * - All nmcli commands run via popen() (read-only) or fork/exec (connect)
 * - std::thread for async scan/connect (same pattern as WifiBackendMock)
 * - Event callbacks broadcast to registered handlers
 * - Zero external dependencies beyond nmcli binary
 *
 * This is a fallback backend - the factory tries wpa_supplicant first.
 * Only used when wpa_supplicant sockets are unavailable (NM manages them).
 *
 * @see wifi_backend_wpa_supplicant.h (primary Linux backend)
 * @see wifi_backend_mock.h (similar threading pattern)
 */
class WifiBackendNetworkManager : public WifiBackend {
    friend class TestableNMBackend; // Unit test access to private parsing methods

  public:
    WifiBackendNetworkManager();
    ~WifiBackendNetworkManager();

    /// NetworkManager holds nothing while it is down, leaving the radio, the
    /// supplicant and DHCP free for wpa_supplicant to drive. A polkit denial is
    /// the opposite case: the daemon answered, so it still owns wlan0 and its
    /// D-Bus-only supplicant, and a second client would fight it for the radio.
    bool supports_wpa_supplicant_fallback() const override {
        return !daemon_refused_access_.load();
    }

    // WifiBackend Interface Implementation

    WiFiError start() override;
    void start_async() override;
    void stop() override;
    bool is_running() const override;

    WiFiError trigger_scan() override;
    WiFiError get_scan_results(std::vector<WiFiNetwork>& networks) override;
    WiFiError connect_network(const std::string& ssid, const std::string& password,
                              bool is_hidden) override;
    /// `nmcli device wifi connect <ssid>` with no password activates the saved
    /// profile with its stored secret.
    WiFiError connect_saved_network(const std::string& ssid) override;
    WiFiError disconnect_network() override;
    WiFiError set_radio_enabled(bool on) override;
    bool is_radio_enabled() const override;
    ConnectionStatus get_status() override;
    bool supports_5ghz() const override;
    bool radio_known_24ghz_only() const override;

    /// NetworkManager has no regulatory-domain setting of its own, so the
    /// country goes to the kernel through `iw reg`. Supported where iw is
    /// installed.
    bool supports_country() const override;
    WiFiError get_country(std::string& code) override;
    WiFiError set_country(const std::string& code) override;

    /// The connection profile in use on the interface, through NetworkManager.
    /// Not when the daemon refused this user (polkit): the apply and its
    /// revert would both be refused.
    bool supports_ipv4_config() const override {
        return ipv4_store_ != nullptr && !daemon_refused_access_.load();
    }
    helix::net::Ipv4Result get_ipv4_config(helix::net::Ipv4Config& out) override;
    helix::net::Ipv4Result prepare_ipv4_change(const helix::net::Ipv4Config& next,
                                               helix::net::Ipv4Snapshot& out) override;
    helix::net::Ipv4Result apply_ipv4_config(const helix::net::Ipv4Snapshot& target,
                                             const helix::net::Ipv4Config& config) override;

  private:
    // Internal State

    std::atomic<bool> running_{false};
    std::atomic<bool> daemon_refused_access_{false}; ///< Last start() hit a polkit denial
    std::mutex start_mutex_;     // Serializes start() against concurrent start_async()
    std::string wifi_interface_; ///< Detected WiFi interface (e.g., "wlan0")
    std::unique_ptr<helix::net::Ipv4SystemStore> ipv4_store_ =
        helix::net::make_network_manager_ipv4_store();

    // Async threads for scan/connect (same pattern as mock backend)
    std::thread scan_thread_;
    std::thread connect_thread_;
    std::atomic<bool> scan_active_{false};
    std::atomic<bool> connect_active_{false};
    /// True while connect_thread_func() runs nmcli: its exit decides the join,
    /// so a status poll then reports a link it sees but does not announce it.
    std::atomic<bool> connect_in_flight_{false};
    /// How long join_held() waits for the link to settle on the joined network.
    std::chrono::milliseconds join_settle_time_{5000};
    /// How far apart the two good readings that confirm a join are.
    std::chrono::milliseconds join_confirm_span_{1000};
    /// Cleared when nmcli rejects the status poll's `--rescan no` as a usage
    /// error: nmcli before 1.12 has no such option.
    std::atomic<bool> list_rescan_option_{true};

    // Cached scan results (protected by mutex)
    std::mutex networks_mutex_;
    std::vector<WiFiNetwork> cached_networks_;

    // SSID of each saved Wi-Fi profile, by profile UUID. A profile's SSID
    // costs one nmcli call, so it is read once per new UUID.
    std::mutex saved_profiles_mutex_;
    std::unordered_map<std::string, std::string> profile_ssids_;

    // Async init thread (used by start_async())
    std::thread init_thread_;
    std::atomic<bool> init_in_progress_{false};

    // Background status polling thread
    std::thread status_thread_;
    std::mutex status_mutex_;    // Protects cached_status_ only
    std::mutex status_cv_mutex_; // Dedicated mutex for condvar wait
    std::condition_variable status_cv_;
    std::atomic<bool> status_running_{false};
    std::atomic<bool> status_refresh_requested_{false};
    ConnectionStatus cached_status_{};        // Protected by status_mutex_
    std::atomic<bool> prev_connected_{false}; // Track transitions for event firing
    /// The kernel's link and address notifications. NetworkManager removes the
    /// address and the radio drops carrier the moment a link deactivates, and
    /// adds the address when DHCP answers, so each one wakes the status poll
    /// instead of leaving the screens on the last poll's answer for up to
    /// kQuietReadInterval. Null when the socket cannot be opened (the reads
    /// then stay kUnsettledReadInterval apart). Opened in start() before the
    /// status thread, then read only by that thread until stop() has joined it.
    std::unique_ptr<helix::net::LinkEvents> link_events_;

    // 5GHz support — computed once at start(), never changes
    std::atomic<bool> supports_5ghz_cached_{false};
    std::atomic<bool> supports_5ghz_resolved_{false};
    /// The radio said it lacks 5 GHz (WIFI-PROPERTIES "5GHZ:no", or an iw
    /// channel list with no 5 GHz entry), as opposed to detection failing.
    std::atomic<bool> known_24ghz_only_{false};
    /// `iw` is installed and this process may set the regulatory domain
    /// (root or CAP_NET_ADMIN). Resolved in start(), off the LVGL thread.
    std::atomic<bool> country_settable_{false};

    // Cached `nmcli radio wifi` state. is_radio_enabled() is polled from the
    // UI thread (WiFiManager::is_enabled), so it must not shell out; the cache
    // is seeded at start(), written by set_radio_enabled(), and refreshed by
    // the background status poll so an external `nmcli radio wifi off` is
    // eventually reflected. Defaults to true — same as the base class — but
    // start() replaces that guess with the real answer.
    std::atomic<bool> radio_enabled_{true};

    // Internal Helpers

    /**
     * @brief Result from exec_nmcli_full() capturing both stdout and stderr
     */
    struct NmcliResult {
        std::string stdout_output;
        std::string stderr_output;
        int exit_code;
    };

    /**
     * @brief Execute an nmcli command and return stdout
     *
     * Uses popen() for read-only commands. Safe because command strings
     * are constructed internally (no user input in command).
     * stderr is suppressed (redirected to /dev/null).
     *
     * @param args Arguments to pass after "nmcli"
     * @return stdout output, or empty string on failure
     */
    std::string exec_nmcli(const std::string& args);

    /**
     * @brief Execute an nmcli command capturing stdout, stderr, and exit code
     *
     * Used for commands where error diagnostics matter (e.g., detecting
     * polkit permission errors). stderr is merged with stdout via 2>&1.
     *
     * @param args Arguments to pass after "nmcli"
     * @return NmcliResult with stdout, stderr, and exit code
     */
    NmcliResult exec_nmcli_full(const std::string& args);

    /**
     * @brief Check that NetworkManager is running and nmcli is available
     * @return WiFiError with status
     */
    WiFiError check_system_prerequisites();

    /**
     * @brief Check if stderr output indicates a polkit permission error
     * @param stderr_output stderr text from nmcli
     * @return true if permission/polkit error detected
     */
    static bool is_polkit_permission_error(const std::string& stderr_output);

    /// What a failed saved join's nmcli stderr means: AUTHENTICATION_FAILED for
    /// a refused or missing secret, NETWORK_NOT_FOUND when the SSID is out of
    /// range, CONNECTION_FAILED otherwise.
    static WiFiResult saved_join_failure(const std::string& nmcli_stderr);

    /**
     * @brief Find the WiFi device managed by NetworkManager
     * @return Interface name (e.g., "wlan0") or empty string
     */
    std::string detect_wifi_interface();

    /**
     * @brief Parse nmcli terse scan output into WiFiNetwork vector
     *
     * Handles nmcli's colon-separated terse format, including escaped colons
     * in SSIDs (\:), empty/hidden SSIDs, and malformed lines.
     *
     * @param output Raw nmcli -t output from "device wifi list"
     * @return Parsed networks
     */
    std::vector<WiFiNetwork> parse_scan_output(const std::string& output);

    /**
     * @brief Parse a single nmcli terse-mode line, respecting escaped colons
     *
     * nmcli -t uses ':' as field separator but escapes literal colons as '\:'.
     * This splits correctly on unescaped colons only.
     *
     * @param line Single line of nmcli -t output
     * @return Vector of unescaped field values
     */
    std::vector<std::string> split_nmcli_fields(const std::string& line);

    /// UUIDs of the Wi-Fi profiles in `nmcli -t -f TYPE,UUID connection show`
    /// output. Only UUID-shaped values are kept: they are later spliced into an
    /// nmcli command line.
    std::vector<std::string> parse_wifi_profile_uuids(const std::string& output);

    /// The SSID in `nmcli -t -f 802-11-wireless.ssid connection show uuid <u>`
    /// output ("802-11-wireless.ssid:<ssid>"), "" when absent.
    std::string parse_profile_ssid(const std::string& output);

    /// SSIDs NetworkManager holds a saved Wi-Fi profile for.
    std::vector<std::string> saved_ssids();

    /// UUIDs of the saved Wi-Fi profiles whose SSID is `ssid`.
    std::vector<std::string> saved_profile_uuids(const std::string& ssid);

    /// Shared body of connect_network() and connect_saved_network().
    WiFiError start_connect(const std::string& clean_ssid, const std::string& password,
                            bool is_hidden, bool saved_join);

    /**
     * @brief Validate SSID/password for shell safety and sanity
     *
     * Rejects control characters, null bytes, excessive length.
     * Same validation as wpa_supplicant backend's validate_wpa_string().
     *
     * @param input String to validate
     * @param field_name "SSID" or "password" for error messages
     * @return Validated string, or empty on failure
     */
    std::string validate_input(const std::string& input, const std::string& field_name);

    /**
     * @brief Fire a registered event callback
     * @param event_name Event type (e.g., "SCAN_COMPLETE", "CONNECTED")
     * @param data Optional event data
     */
    void fire_event(const std::string& event_name, const std::string& data = "");

    /// A scan's networks from `device wifi list` output, noting their bands on
    /// the radio (note_scanned_bands).
    std::vector<WiFiNetwork> read_scan(const std::string& output);

    /// Marks the radio dual-band once a scan holds a 5 GHz network.
    void note_scanned_bands(const std::vector<WiFiNetwork>& networks);

    // Thread functions for async operations
    void scan_thread_func();
    void connect_thread_func(std::string ssid, std::string password, bool is_hidden,
                             bool saved_join);

    // Result of one nmcli connect attempt (fork/exec, captures stderr).
    struct ConnectAttempt {
        int exit_code = -1;     // -1 = internal failure (fork/pipe/timeout)
        bool timed_out = false; // true => killed after kConnectTimeoutSeconds
        std::string stderr_out;
    };

    /// Argument vector for `nmcli device wifi connect`, program name excluded.
    /// Pure so tests can pin the shape without a live NetworkManager.
    /// nmcli matches <ssid> against its scan cache; a hidden SSID is never in
    /// it, so a hidden join needs the explicit `hidden yes` pair or nmcli
    /// refuses with "No network with SSID found".
    /// A non-empty `profile_name` adds `name <profile_name>`: nmcli then reuses
    /// only a profile of that name, and creates it when there is none.
    static std::vector<std::string> connect_argv(const std::string& ssid,
                                                 const std::string& password, bool is_hidden,
                                                 const std::string& iface,
                                                 const std::string& profile_name = "");

    // Single fork/exec of `nmcli device wifi connect`. Returns exit_code + stderr.
    // Honours connect_active_ for cancellation.
    ConnectAttempt try_nmcli_connect(const std::string& ssid, const std::string& password,
                                     bool is_hidden, const std::string& profile_name = "",
                                     std::chrono::milliseconds timeout = std::chrono::seconds(30));

    /// `nmcli <args>` without a shell, stderr captured. A `cancellable` run is
    /// killed once connect_active_ drops.
    ConnectAttempt run_nmcli(const std::vector<std::string>& args,
                             std::chrono::milliseconds timeout, bool cancellable = true);

    struct SavedKey {
        std::string uuid;
        std::string psk;
    };

    /// The first of `uuids` whose personal WPA/WPA3 key can be rewritten and
    /// put back, with the key it holds.
    std::optional<SavedKey> updatable_profile(const std::vector<std::string>& uuids);

    /// Writes the profile's key. `temporary` changes what NetworkManager holds
    /// in memory and leaves the file, and is cancellable; otherwise it is saved.
    ConnectAttempt set_profile_key(const std::string& uuid, const std::string& psk, bool temporary);

    /// Whether the interface got past association with profile `uuid`, which
    /// means its key was accepted. True when that cannot be read.
    bool past_association(const std::string& uuid);

    /// Whether a failed typed join may be retried on a fresh profile: nmcli
    /// tried the network and the activation failed. A network out of range,
    /// a refused permission, bad input or a failed fork is not retried.
    static bool may_retry_on_fresh_profile(const ConnectAttempt& attempt);

    /// The fields read from each old profile.
    static constexpr const char* kProfileSettingFields =
        "connection.interface-name,connection.autoconnect,connection.autoconnect-priority,"
        "ipv4.method,ipv4.addresses,ipv4.gateway,ipv4.dns,ipv4.routes,ipv6.method,"
        "ipv6.addresses,802-11-wireless.cloned-mac-address,802-11-wireless.mode,"
        "802-11-wireless-security.key-mgmt,802-11-wireless-security.psk-flags";

    /// `key:value` lines of terse nmcli output, by key.
    std::map<std::string, std::string> parse_terse_fields(const std::string& output);

    /// Whether a profile's kProfileSettingFields hold anything a new profile
    /// made by `nmcli device wifi connect` would not: an address, gateway, DNS
    /// or route, a non-DHCP method, a cloned MAC, autoconnect off, a priority or
    /// enterprise security.
    static bool profile_holds_own_settings(const std::map<std::string, std::string>& fields);

    /// Sorts the SSID's old profiles for a fresh-profile retry: `replaced` gets
    /// those on this radio or unbound and not active on another device. False
    /// when one of those holds settings of its own, which a new profile would
    /// silently drop, or when a profile cannot be read: nothing is replaced then.
    /// `malformed_only` also refuses a profile that names its key-mgmt.
    bool replaceable_profiles(const std::vector<std::string>& uuids,
                              std::vector<std::string>& replaced, bool malformed_only = false);

    /// What the interface showed after nmcli's exit 0.
    enum class JoinCheck {
        HELD,        ///< On the network in two readings join_confirm_span_ apart
        UNCONFIRMED, ///< Seen there with no time for a second reading, or never readable
        NOT_HELD,
    };

    /// join_held()'s decision, fed one reading of the interface at a time.
    struct JoinWatch {
        std::chrono::steady_clock::time_point deadline;
        std::chrono::milliseconds confirm_span;
        std::chrono::steady_clock::time_point next{}; ///< When to read again
        std::optional<std::chrono::steady_clock::time_point> good_since{};
        bool state_read = false;

        /// Takes a reading made at `now`: whether the interface is on the
        /// network, nullopt when it could not be read. Returns the answer once
        /// there is one, else nullopt with `next` set.
        std::optional<JoinCheck> take(std::optional<bool> on_network,
                                      std::chrono::steady_clock::time_point now);
    };

    /// Whether the interface stays activated on `ssid`, DHCP answered or not,
    /// which nmcli's exit 0 alone does not show. Waits for up to
    /// join_settle_time_ but not past `deadline`.
    JoinCheck join_held(const std::string& ssid, std::chrono::steady_clock::time_point deadline);

    // Delete a saved connection profile, selected by "id" (its name) or "uuid".
    // Best-effort, fork/exec to avoid shell injection with caller-supplied SSIDs.
    // Returns true if nmcli exited 0.
    bool delete_connection_profile(const char* selector, const std::string& value);

    /**
     * @brief Ask NetworkManager whether the WiFi radio is on
     *
     * Blocking (popen). Returns nullopt when nmcli's answer is unparseable —
     * a transient nmcli failure must not be mistaken for "radio on", which is
     * how the inherited base default made the UI switch snap back.
     */
    std::optional<bool> query_radio_enabled();

    // Status polling

    /// Timed reads while DHCP is pending: the address is the news awaited.
    static constexpr std::chrono::seconds kAwaitingIpv4ReadInterval{1};
    /// Timed reads while the last answer may not be final.
    static constexpr std::chrono::seconds kUnsettledReadInterval{5};
    /// Timed reads of a quiet link.
    static constexpr std::chrono::seconds kQuietReadInterval{60};
    /// How long a kernel event or a request keeps the link unsettled:
    /// NetworkManager changes state after the kernel does, and holds a link
    /// that lost its access point for 15 s before it gives it up.
    static constexpr std::chrono::seconds kSettleTime{20};

    /// Whether the status thread asks NetworkManager now. @p unsettled: the
    /// last read failed, an event or request is younger than kSettleTime, or
    /// there are no kernel events to wake on.
    static bool status_read_due(bool requested, bool link_event, bool awaiting_ipv4, bool unsettled,
                                std::chrono::milliseconds since_read);

    void status_thread_func();

    /// Cache one freshly polled status, then fire CONNECTED / DISCONNECTED if the
    /// connection state transitioned. Split out of status_thread_func() so the
    /// transition rule has a single implementation the unit tests drive directly
    /// instead of restating (#1059). Returns the event fired, or "" for no change.
    std::string apply_polled_status(const ConnectionStatus& fresh_status);
    // Actual nmcli calls (background thread only). Returns nullopt when the
    // underlying `device show` query fails/returns nothing — a transient nmcli
    // or popen error, distinct from a genuine disconnected state — so callers
    // can keep the last-known status instead of reporting a false disconnect
    // (prestonbrown/helixscreen#1059).
    std::optional<ConnectionStatus> poll_status_now();
    void request_status_refresh(); // Wake status thread for immediate poll
};

#endif // __APPLE__
