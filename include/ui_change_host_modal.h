// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lan_sweep.h"
#include "mdns_discovery.h"
#include "moonraker_liveness.h"
#include "printer_discovery_list.h"
#include "utils/network_validation.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/**
 * @file ui_change_host_modal.h
 * @brief The connection-failed prompts: confirmations offered when Moonraker is unreachable
 *
 * Change Address opens the Change Host page (ui_change_host_overlay.h).
 */
namespace helix::ui {

/// A printer chooser closed on a selection: the prompt it was holding belongs to the
/// connection the user just moved away from, so it is dropped rather than shown.
void drop_held_connection_failed();

/**
 * @brief Prompt that the printer is unreachable, offering to fix the address
 *
 * Replaces an OK-only error modal for CONNECTION_FAILED: on a stale address,
 * acknowledging the error leaves the user exactly where they started, and the
 * setting itself is buried under Settings > Connection > Host.
 *
 * Safe to call from any thread — marshals itself to the main thread, which the
 * libhv event-loop thread relies on.
 *
 * @param title   Dialog title
 * @param message Body text; should name the host:port that could not be reached
 */
void show_connection_failed_modal(const std::string& title, const std::string& message);

/// Which connection-failed prompt an outage gets.
enum class ConnectionFailedPrompt {
    Unreachable,            ///< The reported message: Reconnect, and Change Address when remote
    MoonrakerDownRestart,   ///< Moonraker on this printer is not running: Restart Moonraker
    MoonrakerDownNoRestart, ///< Same, on a printer with no known way to restart it: Reconnect
    MoonrakerDownRemote,    ///< The remote host refused Moonraker's port: no restart offered
};

/**
 * @brief The prompt for an outage
 *
 * @param same_host         The configured Moonraker is this host
 * @param verdict           The outage monitor's verdict (moonraker_liveness::current_verdict())
 * @param restart_supported This host has a known way to restart Moonraker
 */
ConnectionFailedPrompt connection_failed_prompt(bool same_host,
                                                helix::moonraker_liveness::Verdict verdict,
                                                bool restart_supported);

/**
 * @brief Show, or replace, the connection-failed prompt for the current verdict
 *
 * The outage monitor calls this when Moonraker turns out to be down after the client
 * already reported the outage. Main thread only. A prompt of the same kind already
 * open is left as it is.
 */
void present_moonraker_down_prompt();

/// Close the connection-failed prompt, if one is open. Main thread only.
void close_connection_failed_prompt();

/// How long the connection-failed prompt browses mDNS before it shows.
/// Under MdnsDiscovery's 3.5s query cycle, so the stop lands in its idle wait rather than
/// a socket read, and the first query's answers are all in.
constexpr uint32_t kRediscoveryWindowMs = 3000;

/**
 * @brief The one discovered Moonraker that is the saved printer at another address
 *
 * A printer is recognised by hostname, compared without case, ".local" or a trailing dot.
 * Empty when no printer carries any of @p identities, when more than one does, when one
 * still answers at the saved address (the address is not what is wrong), or when the saved
 * host is a name rather than an IP literal.
 */
std::optional<DiscoveredPrinter> find_moved_printer(const std::vector<DiscoveredPrinter>& found,
                                                    const std::string& saved_host, int saved_port,
                                                    const std::vector<std::string>& identities);

/// Where the connection-failed prompt gets its one-shot mDNS browse. Unset, it does not
/// browse at all; the app sets it at startup, outside --test.
void set_printer_rediscovery_source(std::function<std::unique_ptr<IMdnsDiscovery>()> source);

} // namespace helix::ui
