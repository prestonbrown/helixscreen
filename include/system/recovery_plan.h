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

/// Attempts at one install request before recovery drops it: an intact app is booted again, a
/// damaged one reinstalled. An attempt is counted as it starts, so one the board dies in (a
/// brownout at WiFi association or mid-download) counts too.
inline constexpr int kRequestAttempts = 3;
/// Recovery's own crash restarts in a row before it boots an intact app without doing anything.
inline constexpr int kCrashLimit = 3;
/// Installs of the last good release that failed on its bytes (is_content_failure()) before a
/// reinstall stops offering it.
inline constexpr int kGoodRecordAttempts = 2;
/// Attempts at the last good release of any outcome before a reinstall stops offering it, so a
/// transport that always fails on it (a proxy cutting at the same byte) falls through to the
/// channels.
inline constexpr int kGoodRecordTries = 5;
/// Install attempts in a row that never finished (the board reset mid-attempt, whatever the reset
/// reason) or brownout resets, with no app to boot, before recovery stops trying: each try is
/// another erase and another sag on a supply that cannot carry the board.
inline constexpr int kInterruptedLimit = 3;
/// Starts of a whole app cut by a power-on or brownout reset before it confirmed, started again
/// before the start counts as failed. The bootloader marks any start that never confirmed
/// aborted; a panic or watchdog reset is the app's own failure and is never retried.
inline constexpr int kUnconfirmedRetries = 2;

/// How long a rollback that recovery gave up for want of a network or mirror waits before the
/// update starts again.
inline constexpr int kRollbackRetryWaitS = 10 * 60;

/// Why the board last reset, as far as the plan cares.
enum class ResetCause {
    Other,    ///< software restart, panic, watchdog: the code that ran chose or caused it
    PowerOn,  ///< power applied or the EN pin pulled (an ESP32-S3 reports both as power-on)
    Brownout, ///< the supply sagged below the brownout detector
};

/// What recovery last set out to do, as it stood when the board reset. Only an aborted ota_0
/// that recovery was starting, or waiting to start, is a start that was cut; one cut in the
/// middle of an install attempt of recovery's own is not.
enum class Doing {
    Nothing,        ///< an install attempt, or nothing an aborted ota_0 could come from
    StartingApp,    ///< it started the app
    WaitingToStart, ///< it was waiting out a weak supply before starting the app again
    RollingBack,    ///< it was putting the last good release back over an update whose starts
                    ///< browned out
};

struct BootFacts {
    bool request_present = false; ///< the main app asked for an install
    int request_attempts = 0;     ///< attempts started at the current request and not finished
    bool image_verifies = false;  ///< ota_0 holds an app image that passes esp_image_verify
    SlotState state = SlotState::NoEntry;
    bool wifi_saved = false;    ///< NVS holds a network to join
    int crashes = 0;            ///< recovery's own crash restarts in a row
    int interrupted = 0;        ///< attempts cut short and brownouts since the app last ran
    bool retry_granted = false; ///< a PowerTooWeak wait ran out: one more attempt is allowed
    /// What recovery last set out to do before this start.
    Doing doing = Doing::Nothing;
    ResetCause reset = ResetCause::Other;
    /// An NVS write this start failed: counts and one-shot flags may not stick, so nothing is
    /// retried on their strength, and nothing waits on a grant that could not be stored: an
    /// intact app starts, anything else is installed.
    bool store_failed = false;
    /// A last good release is recorded that a reinstall would still offer
    /// (choose_reinstall()), and it is not the version in ota_0.
    bool other_good_release = false;
    int unconfirmed = 0; ///< starts cut by the power and tried again since the app last confirmed
};

/// The stored interrupted count at a start: one more when an attempt was still marked running (the
/// board reset in the middle of it: a supply that cuts out entirely reads as a power-on) or the
/// reset was a brownout, else unchanged. Never cleared by a reset of any kind; recovery clears it
/// when it hands off to the app.
int next_interrupted(int stored, bool attempt_was_running, bool brownout_reset);

/// How long PowerTooWeak waits before one more attempt, in seconds: 1 hour after the limit is
/// first reached, then 4 hours, then 24 hours for every later one.
int power_retry_delay_s(int interrupted);

/// ota_0 holds a whole app that has not failed to start. Recovery writes ota_0 header-last
/// (ota::HeaderLastWriter): the first sector is erased before anything else and written only
/// once the whole image hashed right, so an install that was cut short or refused leaves an
/// image that does not verify, and a verifying one is either the old app or a whole new one.
bool slot_intact(const BootFacts& facts);

enum class Action {
    InstallRequested, ///< install the release the main app asked for
    Reinstall,        ///< ota_0 is missing, broken or failed to start: put a working release back
    BootMain,         ///< ota_0 is fine: select it and restart into it
    PowerTooWeak,     ///< attempts or starts keep dying: dim, wait power_wait_s, try once more
};

/// What a PowerTooWeak wait tells the user it is waiting on.
enum class WaitReason {
    Power,    ///< the supply sags: use a stronger one
    Download, ///< the rollback's download could not be made: the update starts again meanwhile
};

struct Plan {
    Action action = Action::BootMain;
    /// Run the WiFi setup portal before anything else: there is a download to make and no network
    /// to make it on. Never when booting the app, which has its own setup.
    bool provision_first = false;
    /// Clear the install request: no attempt is left (request_attempts_left()).
    bool drop_request = false;
    /// Open the setup portal when the saved network does not answer. Not while the app that
    /// asked for an install is intact: it has its own setup, so recovery counts a failed attempt
    /// and boots it rather than wait on a portal.
    bool portal_allowed = true;
    /// The action is about starting the app, not installing one: BootMain starts again an app
    /// whose start the power cut, PowerTooWeak waits because such starts keep browning out.
    bool retry_start = false;
    /// The unconfirmed count to store: one more for each start tried again, zero once the app
    /// confirmed (otadata VALID, or blank after it handed off).
    int unconfirmed = 0;
    /// How long PowerTooWeak waits, in seconds, and why.
    int power_wait_s = 0;
    WaitReason wait_reason = WaitReason::Power;
    /// The Reinstall puts the last good release back over an update whose starts browned out
    /// (Doing::RollingBack); once it activates, the app is told why (UpdateNotice::RolledBack).
    bool rollback = false;
};

Plan plan(const BootFacts& facts);

/// Whether a request gets another attempt: @p attempts (counted at the request so far) is below
/// kRequestAttempts, and the count can grow (@p store_failed: an NVS write failed this start).
bool request_attempts_left(int attempts, bool store_failed);

/// What recovery does when an attempt at a request fails.
enum class RequestFailure {
    TryAgain, ///< restart in a minute; the next start's plan() decides afresh
    GiveBack, ///< clear the request, leave the app a note and boot it now
};

/// An attempt at a request failed. @p attempts counts it; @p app_whole: ota_0 held an intact app
/// at this start (slot_intact()) and nothing has been written to it since; @p store_failed as for
/// request_attempts_left(). The app is given back once no attempt is left. While ota_0 holds no
/// whole app there is nothing to give back: recovery tries again, and plan() reinstalls once the
/// request is dropped.
RequestFailure after_failed_request(int attempts, bool app_whole, bool store_failed);

/// Whether two version strings name the same release. An app's own version is `git describe`
/// ("v1.2.0-beta.2") and a manifest's is bare ("1.2.0-beta.2"); both parse through
/// version::parse_version, the updater's own parser. Strings that do not parse match only byte
/// for byte.
bool same_version(std::string_view a, std::string_view b);

/// The published release an app's own version names: "1.2.0-beta.2" for "v1.2.0-beta.2". None
/// for a build between releases ("v1.2.0-beta.2-5-gabc1234"), a dirty tree, or a version that
/// does not parse: the mirror has no image for those.
std::optional<std::string> release_version(std::string_view app_version);

/// @p app_version as a notice names it after its "v": the release for a published one, else the
/// version without the one leading 'v' `git describe` gives it.
std::string notice_version(std::string_view app_version);

/// A release recovery installed: enough to install it again without its manifest, whose sha256
/// and size were checked against a signed manifest when it was first installed.
struct InstallRecord {
    std::string version; ///< "1.2.0"
    std::string tag;     ///< "v1.2.0"
    ota::ImageEntry image;
};

/// A record for a running app recovery did not install (one flashed over USB), so a failed update
/// can return to it: the mirror keeps every release's image under its tag. @p sha256 and @p size
/// are the image in ota_0. None when @p app_version is not a published release.
std::optional<InstallRecord> record_for_running(std::string_view app_version, std::string sha256,
                                                std::uint64_t size);

/// What becomes of the good record when the app that is running asks for an install.
enum class GoodUpdate {
    Keep,             ///< the good record stands
    PromoteInstalled, ///< the release recovery installed is running and confirmed: it is good
    RecordRunning,    ///< a release recovery did not install is running: record it
                      ///< (record_for_running)
};

/// The app in ota_0 is @p running_version. Only an app that handed off cleanly is vouched for:
/// its image intact and otadata blank (the handoff) or VALID. A start that failed is never good.
GoodUpdate good_update(const BootFacts& facts, std::string_view running_version,
                       const std::optional<InstallRecord>& installed,
                       const std::optional<InstallRecord>& good);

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

struct ReinstallFacts {
    std::optional<InstallRecord> good;
    int good_failures = 0; ///< installs of @p good that failed on content since it was recorded
    int good_tries = 0;    ///< attempts at @p good of any outcome since it was recorded
    std::string failed_version; ///< the version in ota_0 that failed to start; empty when none
    std::string floor_version;  ///< recovery's own version: a channel release below it is refused
    std::vector<ChannelHead> heads;
    int same_version_retries = 0; ///< reinstalls of failed_version so far
};

/// Whether a reinstall offers @p good: it is recorded, is not @p failed_version, failed on content
/// fewer than kGoodRecordAttempts times and was tried fewer than kGoodRecordTries times.
bool offers_good_record(const std::optional<InstallRecord>& good, int good_failures, int good_tries,
                        std::string_view failed_version);

/// What to install after the version in ota_0 failed to start, or when ota_0 holds no image.
/// The good record comes first unless it is the version that failed, its install failed on
/// content kGoodRecordAttempts times, or it was tried kGoodRecordTries times, then the first
/// channel serving another version. With nothing else to offer, the failed version itself is
/// installed once more (a hash-checked rewrite repairs flash that went bad), and only while
/// same_version_retries is 0.
///
/// A channel's release is taken only at or above the floor: the newest of the good record's
/// version, the failed version and floor_version, where each parses. Over plain HTTP a replayed
/// old manifest still verifies, so an older release comes back only from the good record, whose
/// sha256 is pinned in NVS.
ReinstallChoice choose_reinstall(const ReinstallFacts& facts);

/// Whether @p served, from a manifest that verified, is exactly the image the HelixScreen app
/// asked for: @p version, with @p sha256 and @p size. Anything else served in its place (a
/// replayed older manifest, or a release published since the app checked) is not installed.
bool served_is_requested(const ota::Release& served, std::string_view version,
                         std::string_view sha256, std::uint64_t size);

/// The image an install request pins: the HelixScreen app checked the signed manifest, its
/// version against its own and the user's confirmation for a downgrade, and chose this.
struct RequestPin {
    std::string version;
    std::string sha256;
    std::uint64_t size = 0;
};

enum class RequestCheck {
    Install,   ///< the channel still serves the pinned image: RequestSelection::selection
    NotServed, ///< the channel serves another release or image: the request is void
    Refused,   ///< the manifest was refused (signature, no build, ...): selection.verdict says why
};

struct RequestSelection {
    RequestCheck check = RequestCheck::Refused;
    ota::Selection selection;
};

/// What to do with an install request, from @p channel's signed manifest. The pin carries the
/// app's decision, so the version is not ranked again against what ota_0 holds (a build between
/// releases reports a version that ranks above the next prerelease); the manifest must verify
/// and serve exactly the pinned image.
RequestSelection select_requested(std::string_view manifest,
                                  const release_signature::Signatures& sigs,
                                  std::string_view channel,
                                  const release_signature::ChannelKeys& keys,
                                  std::string_view board_key, std::uint64_t slot_bytes,
                                  std::string_view image_key, const RequestPin& pin);

/// Whether a failed install says something about the image itself (the mirror served bytes that
/// are not the release) rather than about the network. Only these count against a good record;
/// a body that ends early (Truncated) is a dropped connection as often as anything. A 4xx answer
/// to the GET (@p http_status, 0 when no response came) says the mirror has no such image.
bool is_content_failure(ota::ApplyResult result, int http_status);

/// The channels a reinstall asks, in order: @p saved first, then stable, then beta, each once.
std::vector<std::string> reinstall_channels(std::string_view saved);

} // namespace helix::recovery
