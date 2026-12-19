// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The K-Touch has one app slot (ota_0) and a recovery app in `factory`. The app cannot write the
// slot it runs from, so an update is handed to recovery: the app leaves an install request in NVS,
// selects `factory` and restarts, and recovery installs the release and selects ota_0 again.
// Recovery re-reads and re-verifies the signed channel manifest itself and installs only the image
// the request pins (version, sha256 and size), so a replayed or newer manifest cannot substitute
// another release.

#include "esp_partition.h"
#include "nvs.h"

#include <cstdint>
#include <optional>
#include <string>

namespace helix::esp::handoff {

/// The manifest entry both apps read: `assets.esp32-ktouch.main`.
inline constexpr const char* kBoardKey = "esp32-ktouch";
inline constexpr const char* kImageKey = "main";

/// The network the HelixScreen app saved (WifiBackendEsp, the provisioning portal) and recovery
/// joins.
inline constexpr char kWifiNamespace[] = "wifi";
inline constexpr char kWifiKeySsid[] = "ssid";
inline constexpr char kWifiKeyPsk[] = "psk";

/// Reads string @p key from the open @p handle into @p out, which is untouched unless this
/// returns ESP_OK.
esp_err_t nvs_read_string(nvs_handle_t handle, const char* key, std::string& out);

struct Request {
    std::string channel; ///< "stable", "beta" or "dev"
    std::string version; ///< the version the app selected, "1.2.0"
    std::string sha256;  ///< its image's sha256 in the manifest the app verified
    std::uint64_t size = 0;
    bool allow_downgrade = false;
};

/// The recovery app's partition (`factory`), or null on a two-slot table.
const esp_partition_t* recovery_partition();

/// The single app slot (ota_0), or null.
const esp_partition_t* app_partition();

/// True when the table on flash has the recovery app and one app slot. A table without them
/// (the two-slot layout) cannot take an update over the air.
bool single_slot_layout();

/// Stores @p request and the channel it names (the one a later reinstall asks first).
/// A new request starts with no attempts counted.
bool write_request(const Request& request);
std::optional<Request> read_request();
void clear_request();

/// Attempts started at the current request (recovery::kRequestAttempts drops it). Recovery counts
/// one before it joins WiFi, so an attempt the board dies in still counts; clear_request() ends
/// the count with the request.
int request_attempts();
void note_request_attempt();

/// A note the recovery app leaves when it gives a request up without installing it
/// (recovery::encode_request_note()). The app reports it once and clears it.
void write_request_note(const std::string& note);
std::string read_request_note();
void clear_request_note();

/// A write above (clearing the request, the note, counting an attempt) failed since start; each
/// is logged.
bool write_failed();

/// The channel the last request named, or empty.
std::string saved_channel();

/// Selects the recovery app for the next boot. otadata is erased, so a power cut from here until
/// recovery selects ota_0 again always boots recovery.
bool select_recovery();

} // namespace helix::esp::handoff
