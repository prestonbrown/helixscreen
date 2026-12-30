// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_retarget.h"

#include "ui_emergency_stop.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/text_io.h"
#include "host_identity.h"
#include "i_moonraker_client.h"
#include "lap_log.h"
#include "moonraker_manager.h"
#include "print_history_manager.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "sound_manager.h"
#include "spool_save_queue.h"
#include "spool_tag_service.h"
#include "utils/network_validation.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "system/moonraker_local_probe.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "hv/json.hpp"

namespace helix {

namespace {

/// The disconnect looks exactly like an unexpected drop; suppress the recovery dialog so an
/// intentional one doesn't raise it.
IMoonrakerClient* disconnect_for_retarget() {
    IMoonrakerClient* client = get_moonraker_client();
    if (!client || !get_moonraker_manager()) {
        spdlog::error("[PrinterRetarget] Cannot reconnect - client or manager unavailable");
        return nullptr;
    }
    EmergencyStopOverlay::instance().suppress_recovery_dialog(recovery_suppression::SHORT);
    client->disconnect();
    return client;
}

/// "host:port" of each saved address whose Moonraker refused loopback this session.
std::mutex g_loopback_declined_mutex;
std::vector<std::string> g_loopback_declined;

std::string address_key(const std::string& host, int port) {
    return text_io::to_lower(host) + ":" + std::to_string(port);
}

bool loopback_declined(const std::string& host, int port) {
    std::lock_guard<std::mutex> lock(g_loopback_declined_mutex);
    return std::find(g_loopback_declined.begin(), g_loopback_declined.end(),
                     address_key(host, port)) != g_loopback_declined.end();
}

/// A Moonraker on this machine saved under its LAN address or host name is reached over
/// loopback, so a drop of the LAN link leaves the screen connected to it, unless that
/// Moonraker refused loopback earlier this session.
void reach_own_moonraker_over_loopback(moonraker_auth::Credential& c) {
#if defined(HELIX_PLATFORM_ESP32)
    (void)c;
#else
    if (c.port <= 0 || c.port > 65535 || !names_this_machine(c.host) ||
        loopback_declined(c.host, c.port)) {
        return;
    }
    std::string host = moonraker_connect_host(
        c.host, true, diag::listeners_on_port(static_cast<uint16_t>(c.port)));
    if (host != c.host) {
        spdlog::debug("[PrinterRetarget] {} is this machine; connecting over {}", c.host, host);
        c.saved_host = std::move(c.host);
        c.host = std::move(host);
    }
#endif
}

/// The new printer's first status replaces the live values; an unreachable one never sends
/// any, so the previous printer's job, message, temperatures and history are cleared here
/// rather than shown as the new printer's.
void forget_previous_printer() {
    PrinterState& ps = get_printer_state();
    nlohmann::json neutral = {
        {"print_stats", {{"state", "standby"}, {"filename", ""}, {"message", ""}}},
        {"display_status", {{"message", nullptr}, {"progress", 0.0}}},
        {"heater_bed", {{"temperature", 0.0}, {"target", 0.0}}}};
    for (const auto& [name, info] : ps.temperature_state().extruders()) {
        neutral[name] = {{"temperature", 0.0}, {"target", 0.0}};
    }
    ps.update_from_status(neutral);
    // Chamber air controls follow a provider the new printer may not have.
    ps.chamber_air().set_hardware(PrinterDiscovery{});
    // A routine the previous printer was running is not the next one's.
    ps.print_state().set_firmware_activity(nullptr, false);
    ps.capabilities_state().set_motor_compensation(false, false);

    if (PrintHistoryManager* history = get_print_history_manager()) {
        history->forget_printer();
    }
    // The standby above is made up, not the new printer's report.
    ps.print_state().mark_status_unproven();
    // The old printer's cameras must stop with it, not run on the new one's proof.
    ps.capabilities_state().set_webcams({});
}

/// Writes @p api_key to the printer entry at @p entry_path ("/printers/<id>/").
void store_api_key(const std::string& entry_path, const std::string& api_key) {
    Config* config = Config::get_instance();
    const std::string_view key = text_io::trim(api_key);
    // false, not "": the shape a printer with no key has from its defaults.
    if (key.empty()) {
        config->set(entry_path + "moonraker_api_key", false);
    } else {
        config->set(entry_path + "moonraker_api_key", std::string(key));
    }
}

} // namespace

std::string ws_url_for(const moonraker_auth::Credential& c) {
    return "ws://" + c.host + ":" + std::to_string(c.port) + "/websocket";
}

std::string http_url_for(const moonraker_auth::Credential& c) {
    return "http://" + c.host + ":" + std::to_string(c.port);
}

std::string active_printer_ws_url(const std::string& default_host) {
    return ws_url_for(active_printer_credential(default_host));
}

std::string active_printer_http_url(const std::string& default_host) {
    return http_url_for(active_printer_credential(default_host));
}

moonraker_auth::Credential active_printer_credential(const std::string& default_host) {
    return credential_at(Config::get_instance()->df(), default_host);
}

moonraker_auth::Credential printer_credential(const std::string& printer_id) {
    return credential_at("/printers/" + printer_id + "/", "");
}

moonraker_auth::Credential credential_at(const std::string& df, const std::string& default_host) {
    Config* config = Config::get_instance();
    moonraker_auth::Credential c;
    c.host = config->get<std::string>(df + "moonraker_host", default_host);
    c.port = config->get<int>(df + "moonraker_port", helix::kDefaultMoonrakerPort);
    // false, absent or blank: this printer takes no key.
    if (const nlohmann::json* key = config->try_get_json(df + "moonraker_api_key");
        key && key->is_string()) {
        c.api_key = std::string(text_io::trim(key->get<std::string>()));
    }
    reach_own_moonraker_over_loopback(c);
    return c;
}

void set_printer_api_key(const std::string& printer_id, const std::string& api_key) {
    store_api_key("/printers/" + printer_id + "/", api_key);
}

void set_active_printer_api_key(const std::string& api_key) {
    store_api_key(Config::get_instance()->df(), api_key);
}

bool connect_printer(MoonrakerManager& manager, const moonraker_auth::Credential& credential,
                     const std::string& ws_url, const std::string& http_url) {
    // Before the connect: the WebSocket upgrade is the first request that needs it.
    moonraker_auth::set_credential(credential);
    // Tracks PRINT_START progress for this printer, with its own print-start profile.
    // Created before the connect: the observers it installs on the API are then in place
    // before the WebSocket task can call them.
    manager.init_print_start_collector();
    manager.init_print_stop_reason();
    // The capability subjects describe whichever printer was connected before until this
    // one's own discovery completes.
    get_printer_state().capabilities_state().set_hardware_discovered(false);
    spdlog::debug("[PrinterRetarget] Connecting to {}", ws_url);
    if (manager.connect(ws_url, http_url) != 0) {
        spdlog::error("[PrinterRetarget] Connecting to {} could not start", ws_url);
        manager.release_print_start_collector();
        return false;
    }
    return true;
}

bool connect_active_printer() {
    MoonrakerManager* manager = get_moonraker_manager();
    if (!manager) {
        spdlog::error("[PrinterRetarget] Cannot connect - no manager");
        return false;
    }
    const moonraker_auth::Credential credential = active_printer_credential();
    return connect_printer(*manager, credential, ws_url_for(credential), http_url_for(credential));
}

bool should_leave_loopback(const moonraker_auth::Credential& live, LoopbackRefusal why,
                           const std::vector<std::string>& listeners) {
    if (live.saved_host.empty() || !is_loopback_host(live.host)) {
        return false;
    }
    if (why == LoopbackRefusal::Login) {
        return true;
    }
    return moonraker_connect_host(live.saved_host, true, listeners) != live.host;
}

bool leave_loopback_if_refused(LoopbackRefusal why) {
#if defined(HELIX_PLATFORM_ESP32)
    (void)why;
    return false;
#else
    const moonraker_auth::Credential live = moonraker_auth::recorded_credential();
    if (live.port <= 0 || live.port > 65535) {
        return false;
    }
    const std::vector<std::string> listeners =
        why == LoopbackRefusal::Connect ? diag::listeners_on_port(static_cast<uint16_t>(live.port))
                                        : std::vector<std::string>{};
    if (!should_leave_loopback(live, why, listeners) ||
        loopback_declined(live.saved_host, live.port)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_loopback_declined_mutex);
        g_loopback_declined.push_back(address_key(live.saved_host, live.port));
    }
    spdlog::warn("[PrinterRetarget] Moonraker refused {} over {}; connecting to {} for the rest "
                 "of this session",
                 why == LoopbackRefusal::Login ? "the login" : "the connection", live.host,
                 live.saved_host);
    if (disconnect_for_retarget()) {
        connect_active_printer();
    }
    return true;
#endif
}

void forget_loopback_refusals() {
    std::lock_guard<std::mutex> lock(g_loopback_declined_mutex);
    g_loopback_declined.clear();
}

bool retarget_printer_connection() {
    // A spool change still on its way belongs to the printer being left. The screen stays up
    // through this, so each one is said here.
    ui::SpoolSaveQueue::instance().abandon_all();
    ui::SpoolSaveQueue::instance().show_abandoned();
    // Before the disconnect: the tag source's lease goes back over this connection.
    spool_tags::detach_printer();
    IMoonrakerClient* client = disconnect_for_retarget();
    if (!client) {
        return false;
    }

    // The old printer's queued frames apply now rather than on top of the new printer.
    LapLog laps("PrinterRetarget");
    get_moonraker_manager()->process_notifications();
    // Telemetry still held belongs to the old printer.
    get_moonraker_manager()->discard_held_status();
    laps.lap("drain notifications");

    AmsState::instance().clear_backends();
    laps.lap("clear filament backends");
    forget_previous_printer();
    laps.lap("forget previous printer");
    // An M300 beeper belongs to the previous printer, and its sequencer thread holds an
    // internal-RAM stack the next WebSocket task may need. The next printer's discovery
    // installs one again only if that printer has a beeper.
    SoundManager::instance().set_moonraker_client(nullptr, /*host_recovery=*/true);
    SoundManager::instance().set_moonraker_client(client);
    laps.lap("drop printer sound");
    get_printer_state().set_active_printer_name(Config::get_instance()->get_active_printer_name());

    return connect_active_printer();
}

} // namespace helix
