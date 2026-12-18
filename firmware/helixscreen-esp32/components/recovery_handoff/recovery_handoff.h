// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The K-Touch has one app slot (ota_0) and a recovery app in `factory`. The app cannot write the
// slot it runs from, so an update is handed to recovery: the app leaves an install request in NVS,
// selects `factory` and restarts, and recovery installs the release and selects ota_0 again.
// Recovery re-reads and re-verifies the signed channel manifest itself and installs only the image
// the request pins (version, sha256 and size), so a replayed or newer manifest cannot substitute
// another release.

#include "esp_partition.h"

#include <cstdint>
#include <optional>
#include <string>

namespace helix::esp::handoff {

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
bool write_request(const Request& request);
std::optional<Request> read_request();
void clear_request();

/// The channel the last request named, or empty.
std::string saved_channel();

/// Selects the recovery app for the next boot. otadata is erased, so a power cut from here until
/// recovery selects ota_0 again always boots recovery.
bool select_recovery();

} // namespace helix::esp::handoff
