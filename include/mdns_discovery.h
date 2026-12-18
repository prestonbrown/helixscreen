// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief Represents a discovered Moonraker printer on the local network
 */
struct DiscoveredPrinter {
    std::string name;          ///< Display name: the model when advertised, else the short host
    std::string hostname;      ///< Full hostname (e.g., "voron.local"); empty when unknown
    std::string ip_address;    ///< Resolved IPv4 address
    uint16_t port;             ///< Service port (usually 7125)
    std::string resource_path; ///< TXT "rp": the IPP queue path; empty when not advertised
    std::string model;         ///< TXT "ty", else TXT "product"; empty when not advertised

    /**
     * @brief Equality operator for deduplication
     *
     * Two printers are considered equal if they have the same IP and port,
     * regardless of hostname differences (same service, different resolution paths).
     */
    bool operator==(const DiscoveredPrinter& other) const {
        return ip_address == other.ip_address && port == other.port;
    }
};

/// @p hostname without a trailing dot or ".local": "voron.local." -> "voron".
inline std::string short_hostname(std::string hostname) {
    if (!hostname.empty() && hostname.back() == '.') {
        hostname.pop_back();
    }
    const std::string suffix = ".local";
    if (hostname.size() > suffix.size() &&
        hostname.compare(hostname.size() - suffix.size(), suffix.size(), suffix) == 0) {
        hostname.resize(hostname.size() - suffix.size());
    }
    return hostname;
}

/// Service attributes discovery keeps from a TXT record.
struct MdnsTxtFields {
    std::string model_name;    ///< TXT "ty" (e.g., "Brother QL-800")
    std::string product;       ///< TXT "product"
    std::string resource_path; ///< TXT "rp" (e.g., "printers/Canon_TS8350")
};

/// Record one TXT key/value pair. An empty value never overwrites a known one.
inline void apply_mdns_txt_entry(MdnsTxtFields& fields, const std::string& key,
                                 const std::string& value) {
    if (value.empty())
        return;
    if (key == "ty") {
        fields.model_name = value;
    } else if (key == "product") {
        fields.product = value;
    } else if (key == "rp") {
        fields.resource_path = value;
    }
}

/// The name a service is listed under: TXT "ty" > TXT "product" > the short hostname.
inline std::string mdns_display_name(const MdnsTxtFields& txt, const std::string& hostname) {
    if (!txt.model_name.empty())
        return txt.model_name;
    if (!txt.product.empty())
        return txt.product;
    return short_hostname(hostname);
}

/// Whether two discovery results list a different set of printers (by IP and port, in
/// any order). Each list holds a printer at most once.
inline bool discovered_printers_differ(const std::vector<DiscoveredPrinter>& a,
                                       const std::vector<DiscoveredPrinter>& b) {
    if (a.size() != b.size())
        return true;
    for (const auto& printer : a) {
        bool found = false;
        for (const auto& other : b) {
            if (printer == other) {
                found = true;
                break;
            }
        }
        if (!found)
            return true;
    }
    return false;
}

/// The printer a complete service record describes. display_name is chosen by the
/// caller, usually mdns_display_name().
inline DiscoveredPrinter make_discovered_printer(const std::string& display_name,
                                                 const std::string& hostname,
                                                 const std::string& ip_address, uint16_t port,
                                                 const MdnsTxtFields& txt) {
    DiscoveredPrinter printer;
    printer.name = display_name;
    printer.hostname = hostname;
    printer.ip_address = ip_address;
    printer.port = port;
    printer.resource_path = txt.resource_path;
    printer.model = !txt.model_name.empty() ? txt.model_name : txt.product;
    return printer;
}

/**
 * @brief Abstract interface for mDNS discovery
 *
 * Allows dependency injection of mock implementations for testing.
 */
class IMdnsDiscovery {
  public:
    using DiscoveryCallback = std::function<void(const std::vector<DiscoveredPrinter>&)>;

    virtual ~IMdnsDiscovery() = default;

    virtual void start_discovery(DiscoveryCallback on_update) = 0;
    virtual void stop_discovery() = 0;
    virtual bool is_discovering() const = 0;
    virtual std::vector<DiscoveredPrinter> get_discovered_printers() const = 0;
};

/**
 * @brief mDNS discovery service for finding Moonraker instances on the local network
 *
 * This class provides network discovery of Moonraker 3D printer API servers using
 * mDNS/DNS-SD (Bonjour/Avahi). It queries for `_moonraker._tcp.local` services
 * and resolves them to IP addresses.
 *
 * Threading model:
 * - Discovery runs on a background thread
 * - Callbacks are dispatched to the main LVGL thread via helix::ui::queue_update()
 * - stop_discovery() blocks until the background thread exits
 *
 * Usage:
 * @code
 * MdnsDiscovery discovery;
 * discovery.start_discovery([](const std::vector<DiscoveredPrinter>& printers) {
 *     for (const auto& printer : printers) {
 *         spdlog::info("Found: {} at {}:{}", printer.name, printer.ip_address, printer.port);
 *     }
 * });
 *
 * // Later...
 * discovery.stop_discovery();
 * @endcode
 */
class MdnsDiscovery : public IMdnsDiscovery {
  public:
    /**
     * @brief Callback type for discovery updates
     *
     * Called on the main thread whenever the list of discovered printers changes.
     * The vector contains all currently known printers (not just new ones).
     */
    using DiscoveryCallback = std::function<void(const std::vector<DiscoveredPrinter>&)>;

    /**
     * @brief Construct an mDNS discovery instance
     *
     * @param service_type mDNS service type to query (default: "_moonraker._tcp.local")
     */
    explicit MdnsDiscovery(std::string service_type = "_moonraker._tcp.local");
    ~MdnsDiscovery();

    // Non-copyable (owns background thread)
    MdnsDiscovery(const MdnsDiscovery&) = delete;
    MdnsDiscovery& operator=(const MdnsDiscovery&) = delete;

    /**
     * @brief Start discovering Moonraker instances on the network
     *
     * Begins periodic mDNS queries for `_moonraker._tcp.local` services.
     * The callback is invoked on the main thread whenever the list of
     * discovered printers changes.
     *
     * If discovery is already running, the callback is updated and
     * an immediate update is dispatched with current results.
     *
     * @param on_update Callback invoked with updated printer list
     */
    void start_discovery(DiscoveryCallback on_update) override;

    /**
     * @brief Stop discovering printers
     *
     * Stops the background discovery thread and clears the callback.
     * This method blocks until the thread has fully exited.
     *
     * Safe to call multiple times or when not discovering.
     */
    void stop_discovery() override;

    /**
     * @brief Check if discovery is currently active
     *
     * @return true if actively discovering, false otherwise
     */
    bool is_discovering() const override;

    /**
     * @brief Get the current list of discovered printers
     *
     * Thread-safe snapshot of currently known printers.
     *
     * @return Vector of discovered printers (may be empty)
     */
    std::vector<DiscoveredPrinter> get_discovered_printers() const override;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace helix
