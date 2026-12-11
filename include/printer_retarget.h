// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "moonraker_auth.h"

#include <string>
#include <vector>

class MoonrakerManager; // NAMESPACE_OK: forward declaration of the global MoonrakerManager

namespace helix {

/// The WebSocket URL of @p credential's host and port.
std::string ws_url_for(const moonraker_auth::Credential& credential);

/// The HTTP base URL of @p credential's host and port.
std::string http_url_for(const moonraker_auth::Credential& credential);

/// The WebSocket URL of the active printer's Moonraker, the one the reconnects below use.
/// @p default_host stands in when the printer has no saved host.
std::string active_printer_ws_url(const std::string& default_host = "");

/// The HTTP base URL of the active printer's Moonraker, for file transfers and REST.
std::string active_printer_http_url(const std::string& default_host = "");

/// The active printer's Moonraker address and API key, from its saved settings: the
/// same host and port active_printer_ws_url() connects to, so the key matches it.
/// This machine saved under its LAN address or host name is connected to at
/// 127.0.0.1 (moonraker_connect_host()), with the saved name kept in saved_host.
moonraker_auth::Credential active_printer_credential(const std::string& default_host = "");

/// The host, port and API key configured for @p printer_id, active or not.
moonraker_auth::Credential printer_credential(const std::string& printer_id);

/// The credential stored in the printer entry at @p entry_path ("/printers/<id>/").
moonraker_auth::Credential credential_at(const std::string& entry_path,
                                         const std::string& default_host);

/// Sets the API key in @p printer_id's settings entry, trimmed; a blank @p api_key
/// stores `false`, the value a printer with no key has.
/// The caller saves the config. The key never leaves that entry.
void set_printer_api_key(const std::string& printer_id, const std::string& api_key);

/// set_printer_api_key() for the active printer.
void set_active_printer_api_key(const std::string& api_key);

/// Connects @p manager to a Moonraker with what every connection has: @p credential
/// recorded for its requests, and the print-start collector, created first. False when
/// the transport could not start (e.g. no internal RAM for its task); there is no
/// collector then.
bool connect_printer(MoonrakerManager& manager, const moonraker_auth::Credential& credential,
                     const std::string& ws_url, const std::string& http_url);

/// connect_printer() to the active printer, through the global manager.
bool connect_active_printer();

/// How a Moonraker reached over loopback turned the connection away.
enum class LoopbackRefusal {
    Connect, ///< The socket connect was refused (ECONNREFUSED).
    Login,   ///< The socket opened, but Moonraker refused this client's login.
};

/// Whether the live connection, recorded as @p live, should go back to the saved address
/// after @p why. Only a connection mapped to loopback (saved_host set) qualifies. A
/// refused login always does: Moonraker trusts by source address, and loopback may not be
/// trusted where the LAN address is. A refused connect does only when @p listeners, the
/// addresses now listening on the port, show a Moonraker loopback cannot reach; with no
/// listener, or one on the wildcard, Moonraker is starting or restarting and loopback stays.
[[nodiscard]] bool should_leave_loopback(const moonraker_auth::Credential& live,
                                         LoopbackRefusal why,
                                         const std::vector<std::string>& listeners);

/// After a refusal of kind @p why, when should_leave_loopback() holds for the recorded
/// credential: remembers for the rest of the session that this saved address is not
/// reached over loopback, and reconnects the active printer at the saved address. True
/// when it did. Main thread only.
bool leave_loopback_if_refused(LoopbackRefusal why);

/// Forgets every loopback refusal of this session.
void forget_loopback_refusals();

/// Points the live connection at the active printer as a different printer than the one it
/// served: disconnects, applies the old printer's queued notifications, drops its AMS
/// backends (discovery builds them only when none exist), shows the new printer's name, then
/// reconnects. False when the connect could not start. Main thread only.
bool retarget_printer_connection();

} // namespace helix
