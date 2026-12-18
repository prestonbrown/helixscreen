// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the K-Touch recovery app does at each start (firmware/helixscreen-recovery). The board has
// one app slot (ota_0) and the recovery app in `factory`; the bootloader starts recovery when
// otadata is blank (a fresh USB flash, or the main app handing off an update) and when ota_0
// failed to start. These are the decisions; the ESP side gathers the facts and acts on them.

#include "system/ota_update.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::recovery {

/// The bootloader's record for ota_0 (esp_ota_img_states_t, plus "no entry").
enum class SlotState {
    NoEntry, ///< otadata is blank: nothing has selected ota_0 since the last handoff or flash
    New,
    PendingVerify,
    Valid,
    Undefined,
    Invalid, ///< the app gave up on itself (esp_ota_mark_app_invalid_rollback_and_reboot)
    Aborted, ///< a start that never confirmed
};

struct BootFacts {
    bool request_present = false; ///< the main app asked for an install
    bool image_verifies = false;  ///< ota_0 holds an app image that passes esp_image_verify
    SlotState state = SlotState::NoEntry;
    bool wifi_saved = false; ///< NVS holds a network to join
};

enum class Action {
    InstallRequested, ///< install the release the main app asked for
    Reinstall,        ///< ota_0 is missing, broken or failed to start: put a working release back
    BootMain,         ///< ota_0 is fine: select it and restart into it
};

struct Plan {
    Action action = Action::BootMain;
    /// Run the WiFi setup portal before anything else: there is no network to download from, or
    /// this is the first boot after a flash and the main app would have none either.
    bool provision_first = false;
};

Plan plan(const BootFacts& facts);

/// A release recovery installed: enough to install it again without its manifest, whose sha256
/// and size were checked against a signed manifest when it was first installed.
struct InstallRecord {
    std::string version; ///< "1.2.0"
    std::string tag;     ///< "v1.2.0"
    ota::ImageEntry image;
};

/// One line per field; empty when @p record has no version.
std::string encode_record(const InstallRecord& record);
/// The record @p text holds, or nothing when it is not one encode_record() wrote.
std::optional<InstallRecord> decode_record(std::string_view text);

/// The newest release a channel serves for this board, or none when it serves nothing usable.
struct ChannelHead {
    std::string channel;
    std::optional<std::string> version;
};

enum class ReinstallSource {
    GoodRecord, ///< the last release recovery installed that then confirmed
    Channel,    ///< ReinstallChoice::channel's newest release
    GiveUp,     ///< nothing to install but the version that already failed twice
};

struct ReinstallChoice {
    ReinstallSource source = ReinstallSource::GiveUp;
    std::string channel;
};

/// What to install after @p failed_version failed to start (empty when ota_0 holds no image).
/// A known-good release other than the failed one comes first, then the first channel in
/// @p heads serving another version. With nothing else to offer, the failed version itself is
/// installed once more (a hash-checked rewrite repairs flash that went bad), and only while
/// @p same_version_retries is 0.
///
/// A channel's release is taken only at or above the floor: the newer of @p good's version and
/// @p failed_version, where each parses. Over plain HTTP a replayed old manifest still verifies,
/// so an older release comes back only from @p good, whose sha256 is pinned in NVS.
ReinstallChoice choose_reinstall(const std::optional<InstallRecord>& good,
                                 std::string_view failed_version,
                                 const std::vector<ChannelHead>& heads, int same_version_retries);

/// Whether @p served, from a manifest that verified, is exactly the image the HelixScreen app
/// asked for: @p version, with @p sha256 and @p size. Anything else served in its place (a
/// replayed older manifest, or a release published since the app checked) is not installed.
bool served_is_requested(const ota::Release& served, std::string_view version,
                         std::string_view sha256, std::uint64_t size);

/// The channels a reinstall asks, in order: @p saved first, then stable, then beta, each once.
std::vector<std::string> reinstall_channels(std::string_view saved);

} // namespace helix::recovery
