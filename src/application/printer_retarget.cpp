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
#include "printer_discovery.h"
#include "printer_state.h"
#include "sound_manager.h"
#include "utils/network_validation.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "system/moonraker_local_probe.h"
#endif

#include <spdlog/spdlog.h>

#include <string>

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

/// A Moonraker on this machine saved under its LAN address or host name is reached over
/// loopback, so a drop of the LAN link leaves the screen connected to it.
void reach_own_moonraker_over_loopback(moonraker_auth::Credential& c) {
#if defined(HELIX_PLATFORM_ESP32)
    (void)c;
#else
    if (c.port <= 0 || c.port > 65535 || !names_this_machine(c.host)) {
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

/// The active printer's Moonraker as "host:port".
std::string active_printer_host_port(const std::string& default_host) {
    const moonraker_auth::Credential c = active_printer_credential(default_host);
    return c.host + ":" + std::to_string(c.port);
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

    if (PrintHistoryManager* history = get_print_history_manager()) {
        history->forget_printer();
    }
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

std::string active_printer_ws_url(const std::string& default_host) {
    return "ws://" + active_printer_host_port(default_host) + "/websocket";
}

std::string active_printer_http_url(const std::string& default_host) {
    return "http://" + active_printer_host_port(default_host);
}

moonraker_auth::Credential active_printer_credential(const std::string& default_host) {
    Config* config = Config::get_instance();
    const std::string df = config->df();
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

bool connect_printer(MoonrakerManager& manager, const std::string& ws_url,
                     const std::string& http_url) {
    // Before the connect: the WebSocket upgrade is the first request that needs it.
    moonraker_auth::set_credential(active_printer_credential());
    // Tracks PRINT_START progress for this printer, with its own print-start profile.
    // Created before the connect: the observers it installs on the API are then in place
    // before the WebSocket task can call them.
    manager.init_print_start_collector();
    manager.init_print_stop_reason();
    spdlog::info("[PrinterRetarget] Connecting to {}", ws_url);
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
    return connect_printer(*manager, active_printer_ws_url(), active_printer_http_url());
}

bool retarget_printer_connection() {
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
