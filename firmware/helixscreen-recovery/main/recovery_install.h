// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The recovery app's side of an install: the signed channel manifest, the image written into
// ota_0 and the records kept in NVS. Every check is the shared one (include/system/ota_update.h).

#include "system/ota_update.h"
#include "system/recovery_plan.h"

#include <functional>
#include <optional>
#include <string>

namespace helix::recovery_install {

/// Reads @p channel's signed manifest and selects its release for this board's single-slot
/// layout, as the HelixScreen app does: against @p installed_version under @p policy. A reinstall
/// passes "0.0.0" and AllowConfirmed to learn what each channel serves, and
/// recovery::choose_reinstall() refuses a release below the last good or failed one. Nothing, with
/// @p error, when the manifest or its signature could not be fetched.
std::optional<ota::Selection> select_from_channel(const std::string& channel,
                                                  const std::string& installed_version,
                                                  ota::DowngradePolicy policy, std::string& error);

/// Streams @p release's image into ota_0, checking its size and sha256, records it as installed
/// and selects ota_0 for the next boot. @p progress gets 0-100.
bool install(const ota::Release& release, const std::function<void(int)>& progress,
             std::string& error);

/// Selects ota_0 as the only boot entry, so a start that fails lands back in recovery.
bool select_app();

/// The last release recovery installed, and the last one that then confirmed.
std::optional<recovery::InstallRecord> installed_record();
std::optional<recovery::InstallRecord> good_record();
/// Marks the installed record good: the app now in ota_0 is that release and confirmed itself.
void promote_installed();

/// How many times @p version has been reinstalled after failing to start.
int retries_for(const std::string& version);
void note_retry(const std::string& version);
void clear_retries();

} // namespace helix::recovery_install
