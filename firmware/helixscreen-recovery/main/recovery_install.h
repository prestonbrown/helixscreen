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

/// Reads @p channel's signed manifest and learns the release it serves for this board's
/// single-slot layout, whatever its version: recovery::choose_reinstall() refuses one below its
/// floor. The manifest is read only when it is at most ota::kMaxRecoveryManifestBytes and the heap
/// can hold it while it is parsed. Nothing, with @p error, when the manifest or its signature could
/// not be fetched.
std::optional<ota::Selection> select_from_channel(const std::string& channel, std::string& error);

/// Reads @p channel's signed manifest, as select_from_channel() does, and checks that it still
/// serves the image @p pin names (recovery::select_requested()).
std::optional<recovery::RequestSelection>
select_requested(const std::string& channel, const recovery::RequestPin& pin, std::string& error);

/// Streams @p release's image into ota_0 header-last, checking its size and sha256, records it as
/// installed and selects ota_0 for the next boot. @p progress gets 0-100. Activated on success;
/// @p http_status is the mirror's answer to the GET, 0 when none came.
ota::ApplyResult install(const ota::Release& release, const std::function<void(int)>& progress,
                         std::string& error, int& http_status);

/// An NVS write failed since recovery started (each is logged): a count or one-shot flag may not
/// have stuck (recovery::BootFacts::store_failed).
bool write_failed();

/// Attempts cut short and brownouts (recovery::next_interrupted()), kept in NVS: RTC memory does
/// not survive a supply that cuts out.
int interrupted();
void store_interrupted(int n);

/// Starts of the app cut by the power and tried again since it last confirmed
/// (recovery::Plan::unconfirmed).
int unconfirmed();
void store_unconfirmed(int n);

/// Set while an attempt (WiFi join and download) runs and cleared on every outcome recovery
/// handles, so one still set at the next start was cut short.
bool attempt_running();
void set_attempt_running(bool running);

/// A PowerTooWeak wait ran out: the next start may make one more attempt. take_retry_grant()
/// reads and clears it.
void grant_retry();
bool take_retry_grant();

/// Recovery is starting the app (recovery::BootFacts::app_starting). take_app_starting() reads
/// and clears it.
void set_app_starting();
bool take_app_starting();

/// Recovery is waiting out a weak supply before starting the app again
/// (recovery::BootFacts::start_wait). take_start_wait() reads and clears it.
void set_start_wait();
bool take_start_wait();

/// Selects ota_0 as the only boot entry, so a start that fails lands back in recovery.
bool select_app();

/// The last release recovery installed, and the last one that then confirmed.
std::optional<recovery::InstallRecord> installed_record();
std::optional<recovery::InstallRecord> good_record();
/// Marks the installed record good: the app now in ota_0 is that release and confirmed itself.
void promote_installed();
/// Records the app in ota_0, which recovery did not install, as the last good release: its
/// image is hashed where it lies. False when it is no published release or does not verify.
bool record_running(const std::string& running_version);
/// Failed installs of the good record since it was recorded.
int good_failures();
void note_good_failure();

/// Attempts at the good record of any outcome since it was recorded.
int good_tries();
void note_good_try();

/// How many times @p version has been reinstalled after failing to start.
int retries_for(const std::string& version);
void note_retry(const std::string& version);
void clear_retries();

} // namespace helix::recovery_install
