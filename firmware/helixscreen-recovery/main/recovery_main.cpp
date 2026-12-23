// SPDX-License-Identifier: GPL-3.0-or-later
//
// The K-Touch recovery app, in the `factory` partition. The bootloader starts it when otadata is
// blank (a fresh USB flash, or the HelixScreen app handing off an update) and when the app in
// ota_0 failed to start or gave up on itself. It decides what to do with the shared rules in
// include/system/recovery_plan.h, sets up WiFi when a download needs it and there is none, installs
// a release into ota_0 from the signed channel manifest, and restarts into it.

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_flash_partitions.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_init.h"
#include "recovery_display.h"
#include "recovery_handoff.h"
#include "recovery_install.h"
#include "recovery_wifi.h"
#include "system/recovery_plan.h"
#include "system/request_note.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace helix;
using recovery::Action;
using recovery::SlotState;

const char* const kTag = "recovery";

constexpr int kJoinTimeoutMs = 30000;
constexpr int kJoinAttempts = 3;
constexpr int kRetryMs = 60 * 1000;
constexpr int kGiveUpRetryMs = 60 * 60 * 1000;
// The setup portal stays up this long, trying the saved network every kSavedRetryMs, before
// recovery restarts and decides again.
constexpr int kPortalTimeoutMs = 20 * 60 * 1000;
constexpr int kSavedRetryMs = 3 * 60 * 1000;
// The power-supply notice stays up until a power cycle; dim keeps the draw down meanwhile.
constexpr uint8_t kPowerNoticeBacklight = 15;

// Recovery's own crash restarts in a row. RTC memory outlives a panic or watchdog reset but not a
// power cut, so the magic word tells a count from the garbage a cold start leaves.
constexpr uint32_t kCrashMagic = 0x52435659;
RTC_NOINIT_ATTR uint32_t s_crash_magic;
RTC_NOINIT_ATTR uint32_t s_crash_count;

int count_crashes() {
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        if (s_crash_magic != kCrashMagic) {
            s_crash_magic = kCrashMagic;
            s_crash_count = 0;
        }
        if (s_crash_count < 255)
            ++s_crash_count;
        break;
    default:
        s_crash_magic = kCrashMagic;
        s_crash_count = 0;
    }
    return static_cast<int>(s_crash_count);
}

// The screen: a title, up to kBodyLines lines of text and a progress bar.
constexpr int kTitleY = 70;
constexpr int kTitleScale = 4;
constexpr int kBodyY = 170;
constexpr int kBodyScale = 2;
constexpr int kBodyLineStep = 26;
constexpr int kBodyLines = 6;
constexpr int kBodyChars = 800 / (8 * kBodyScale);
constexpr int kBarY = 360;
constexpr int kBarH = 24;

std::vector<std::string> wrap(const std::string& text) {
    std::vector<std::string> lines;
    std::string line;
    std::size_t i = 0;
    while (i <= text.size()) {
        std::size_t end = text.find_first_of(" \n", i);
        if (end == std::string::npos)
            end = text.size();
        const std::string word = text.substr(i, end - i);
        if (!line.empty() && line.size() + 1 + word.size() > static_cast<std::size_t>(kBodyChars)) {
            lines.push_back(line);
            line.clear();
        }
        if (!line.empty())
            line += ' ';
        line += word;
        if (end < text.size() && text[end] == '\n') {
            lines.push_back(line);
            line.clear();
        }
        i = end + 1;
    }
    if (!line.empty())
        lines.push_back(line);
    return lines;
}

void show(const char* title, const std::string& body, uint16_t ink = RECOVERY_INK_WHITE) {
    ESP_LOGI(kTag, "%s: %s", title, body.c_str());
    recovery_display_clear_rows(0, 480);
    recovery_display_text(kTitleY, kTitleScale, RECOVERY_INK_ACCENT, title);
    const std::vector<std::string> lines = wrap(body);
    for (std::size_t i = 0; i < lines.size() && i < static_cast<std::size_t>(kBodyLines); ++i)
        recovery_display_text(kBodyY + static_cast<int>(i) * kBodyLineStep, kBodyScale, ink,
                              lines[i].c_str());
}

void show_progress(int percent) {
    recovery_display_bar(kBarY, kBarH, percent, RECOVERY_INK_ACCENT);
}

// Every outcome recovery handles ends here or in boot_app(): the attempt did not die.
[[noreturn]] void restart_after(int ms) {
    recovery_install::set_attempt_running(false);
    vTaskDelay(pdMS_TO_TICKS(ms));
    esp_restart();
}

[[noreturn]] void boot_app() {
    s_crash_count = 0;
    recovery_install::store_interrupted(0);
    recovery_install::set_attempt_running(false);
    // Before the selection: a reset after it leaves a pending app the bootloader aborts, which
    // must find this set. A reset before it finds recovery about to start the app all the same.
    recovery_install::set_doing(recovery::Doing::StartingApp);
    if (!recovery_install::select_app()) {
        show("Recovery", "Could not select the HelixScreen app. Retrying in a minute.",
             RECOVERY_INK_ERROR);
        restart_after(kRetryMs);
    }
    show("Starting HelixScreen", "");
    restart_after(500);
}

// Leaves the app a note on a request given up without an install, for it to report once.
void give_back(const esp::handoff::Request& request, recovery::UpdateNotice why) {
    esp::handoff::write_request_note(recovery::encode_request_note(why, request.version));
}

recovery::ResetCause reset_cause(esp_reset_reason_t reason) {
    switch (reason) {
    case ESP_RST_POWERON:
    case ESP_RST_EXT:
        return recovery::ResetCause::PowerOn;
    case ESP_RST_BROWNOUT:
        return recovery::ResetCause::Brownout;
    default:
        return recovery::ResetCause::Other;
    }
}

SlotState slot_state(const esp_partition_t* app) {
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(app, &state) != ESP_OK)
        return SlotState::NoEntry;
    switch (state) {
    case ESP_OTA_IMG_NEW:
        return SlotState::New;
    case ESP_OTA_IMG_PENDING_VERIFY:
        return SlotState::PendingVerify;
    case ESP_OTA_IMG_VALID:
        return SlotState::Valid;
    case ESP_OTA_IMG_INVALID:
        return SlotState::Invalid;
    case ESP_OTA_IMG_ABORTED:
        return SlotState::Aborted;
    default:
        return SlotState::Undefined;
    }
}

bool image_verifies(const esp_partition_t* app) {
    const esp_partition_pos_t pos = {app->address, app->size};
    esp_image_metadata_t data = {};
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &data) == ESP_OK;
}

std::string app_version(const esp_partition_t* app) {
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(app, &desc) != ESP_OK)
        return {};
    return desc.version;
}

void show_portal(const recovery_wifi::PortalStatus& status) {
    std::string body = "Connect a phone or computer to the WiFi network " + status.ap_ssid +
                       ", then open " + status.address + " to choose this screen's network.";
    if (!status.error.empty())
        body += "\n\n" + status.error;
    show("WiFi setup", body);
}

// True once the board is on a network. A saved network that will not answer is retried, then,
// when @p portal_allowed, the setup portal opens, so a changed password can be fixed from the
// screen's side; the portal keeps trying the saved network and gives up after kPortalTimeoutMs.
bool ensure_network(bool provision_first, bool portal_allowed) {
    recovery_wifi::init();
    if (!provision_first) {
        for (int attempt = 1; attempt <= kJoinAttempts; ++attempt) {
            show("Recovery", "Joining WiFi...");
            std::string error;
            if (recovery_wifi::connect_saved(kJoinTimeoutMs, error))
                return true;
            ESP_LOGW(kTag, "join %d/%d: %s", attempt, kJoinAttempts, error.c_str());
        }
    }
    if (!portal_allowed)
        return false;
    // Waiting on a person is not an attempt the supply has to carry: a power cycle while the
    // portal is up does not count as one cut short.
    recovery_install::set_attempt_running(false);
    const bool joined = recovery_wifi::run_portal(show_portal, kPortalTimeoutMs, kSavedRetryMs);
    recovery_install::set_attempt_running(joined);
    return joined;
}

ota::ApplyResult install_release(const ota::Release& release, int& http_status) {
    show("Installing HelixScreen",
         "Installing v" + release.version + ". Do not power off the screen.");
    show_progress(0);
    std::string error;
    const ota::ApplyResult result =
        recovery_install::install(release, show_progress, error, http_status);
    if (result == ota::ApplyResult::Activated) {
        recovery_install::store_unconfirmed(0);
        return result;
    }
    ESP_LOGE(kTag, "install %s: %s", release.version.c_str(), error.c_str());
    show("Install failed", "v" + release.version + ": " + error + "\n\nRetrying in a minute.",
         RECOVERY_INK_ERROR);
    return result;
}

// The release the HelixScreen app asked for, and only that image: the channel must still serve the
// version, sha256 and size the request pins. The app already weighed the version against its own
// and the user's downgrade choice, so it is not ranked again here. Returns when the request is void
// (the channel serves something else, or no update), so the caller decides what ota_0 needs. The
// caller counted this attempt before it began. A manifest or signature that cannot be fetched is
// tried again a minute later until recovery::after_failed_request() gives the intact app back.
void install_requested(const esp::handoff::Request& request, const esp_partition_t* app,
                       const recovery::BootFacts& facts) {
    const std::string running = facts.image_verifies ? app_version(app) : std::string("0.0.0");
    // Before anything is written: the app that asked is the release to come back to.
    switch (recovery::good_update(facts, running, recovery_install::installed_record(),
                                  recovery_install::good_record())) {
    case recovery::GoodUpdate::PromoteInstalled:
        recovery_install::promote_installed();
        recovery_install::clear_retries();
        break;
    case recovery::GoodUpdate::RecordRunning:
        show("Updating HelixScreen", "Recording the installed version...");
        recovery_install::record_running(running);
        break;
    case recovery::GoodUpdate::Keep:
        break;
    }
    show("Updating HelixScreen", "Checking the " + request.channel + " channel...");
    std::string error;
    const recovery::RequestPin pin{request.version, request.sha256, request.size};
    const std::optional<recovery::RequestSelection> sel =
        recovery_install::select_requested(request.channel, pin, error);
    if (!sel) {
        // Nothing has been written to ota_0 yet, so the app is as whole as it was at this start.
        const int attempts = esp::handoff::request_attempts();
        if (recovery::after_failed_request(attempts, recovery::slot_intact(facts),
                                           recovery_install::write_failed()) ==
            recovery::RequestFailure::GiveBack) {
            ESP_LOGW(kTag, "request for %s given back after %d attempts: %s",
                     request.version.c_str(), attempts, error.c_str());
            give_back(request, recovery::UpdateNotice::NoRelease);
            esp::handoff::clear_request();
            show("Updating HelixScreen", error + "\n\nStarting HelixScreen without the update.",
                 RECOVERY_INK_ERROR);
            boot_app();
        }
        show("Updating HelixScreen",
             error + "\n\nTrying again in a minute (attempt " + std::to_string(attempts) + " of " +
                 std::to_string(recovery::kRequestAttempts) + ").",
             RECOVERY_INK_ERROR);
        restart_after(kRetryMs);
    }
    const ota::Release& served = sel->selection.release;
    if (sel->check == recovery::RequestCheck::NotServed) {
        error = request.channel + " serves v" + served.version + " (" +
                served.app.sha256.substr(0, 12) + "), not the requested v" + request.version +
                " (" + request.sha256.substr(0, 12) + ")";
    } else if (sel->check == recovery::RequestCheck::Install) {
        int http_status = 0;
        if (install_release(served, http_status) == ota::ApplyResult::Activated) {
            esp::handoff::clear_request();
            boot_app();
        }
        restart_after(kRetryMs);
    }
    ESP_LOGW(kTag, "request for %s void: %s", request.version.c_str(), error.c_str());
    give_back(request, sel->check == recovery::RequestCheck::Refused
                           ? recovery::UpdateNotice::NoRelease
                           : recovery::UpdateNotice::Stopped);
    esp::handoff::clear_request();
}

// @p rollback: the release in ota_0 is an update whose starts kept browning out
// (recovery::Plan::rollback); once the last good one is back, the app is told why.
[[noreturn]] void reinstall(const esp_partition_t* app, const recovery::BootFacts& facts,
                            bool rollback) {
    // A version that started and failed is not offered again unless nothing else is. An image
    // that does not verify (a cut mid-install, or bad flash) failed nothing.
    const bool failed_start =
        facts.state == SlotState::Aborted || facts.state == SlotState::Invalid;
    const std::string failed =
        facts.image_verifies && failed_start ? app_version(app) : std::string();
    if (!failed.empty())
        show("Recovery",
             "HelixScreen " + failed + " did not start. Finding a release to install...");
    else
        show("Recovery", "Finding a release to install...");

    std::vector<recovery::ChannelHead> heads;
    std::map<std::string, ota::Release> releases;
    bool any_answered = false;
    for (const std::string& channel : recovery::reinstall_channels(esp::handoff::saved_channel())) {
        std::string error;
        const std::optional<ota::Selection> sel =
            recovery_install::select_from_channel(channel, error);
        recovery::ChannelHead head{channel, std::nullopt};
        if (sel && sel->verdict == ota::Verdict::Available) {
            head.version = sel->release.version;
            releases[channel] = sel->release;
        } else {
            ESP_LOGW(kTag, "%s", error.c_str());
        }
        any_answered = any_answered || sel.has_value();
        heads.push_back(head);
    }

    recovery::ReinstallFacts rf;
    rf.good = recovery_install::good_record();
    rf.good_failures = recovery_install::good_failures();
    rf.good_tries = recovery_install::good_tries();
    rf.failed_version = failed;
    rf.floor_version = esp_app_get_description()->version;
    rf.heads = heads;
    rf.same_version_retries = recovery_install::retries_for(failed);
    const recovery::ReinstallChoice choice = recovery::choose_reinstall(rf);
    const auto& good = rf.good;
    ota::Release release;
    switch (choice.source) {
    case recovery::ReinstallSource::GoodRecord:
        release.version = good->version;
        release.tag = good->tag;
        release.app = good->image;
        break;
    case recovery::ReinstallSource::Channel:
        release = releases[choice.channel];
        break;
    case recovery::ReinstallSource::GiveUp:
        if (!any_answered) {
            show("Recovery", "The release server did not answer. Retrying in a minute.",
                 RECOVERY_INK_ERROR);
            restart_after(kRetryMs);
        }
        show("Recovery",
             failed.empty()
                 ? std::string("No release is available for this screen.")
                 : "HelixScreen " + failed + " did not start, and no other release is available." +
                       "\n\nRetrying in an hour, or reinstall over USB.",
             RECOVERY_INK_ERROR);
        restart_after(kGiveUpRetryMs);
    }
    if (!failed.empty() && recovery::same_version(release.version, failed))
        recovery_install::note_retry(failed);
    // Counted before it starts, so an attempt the board dies in counts too.
    if (choice.source == recovery::ReinstallSource::GoodRecord)
        recovery_install::note_good_try();
    // Before the download, whose first write erases the update: a rollback cut after that still
    // installs the good release on a later start, and the note must outlive it. One that never
    // gets that far leaves the update to start again, and the app drops a note naming its own
    // version.
    if (rollback && !failed.empty())
        esp::handoff::write_request_note(recovery::encode_request_note(
            recovery::UpdateNotice::RolledBack, recovery::notice_version(failed)));
    int http_status = 0;
    const ota::ApplyResult result = install_release(release, http_status);
    if (result == ota::ApplyResult::Activated)
        boot_app();
    // A mirror that is down says nothing about the recorded image; bytes that are not it, or a
    // mirror without it, do.
    if (choice.source == recovery::ReinstallSource::GoodRecord &&
        recovery::is_content_failure(result, http_status))
        recovery_install::note_good_failure();
    restart_after(kRetryMs);
}

// Every try is another sag, and an install another erase: no WiFi and a dim screen until the wait
// runs out, then one more attempt. There is no wall clock (no RTC battery, no network time), so
// the notice counts down. A power cycle during an install's wait starts the wait again; one
// during a start's wait starts the app once more (recovery::Doing::WaitingToStart).
[[noreturn]] void wait_for_power_retry(int wait_s, bool starting, recovery::WaitReason why) {
    recovery_install::set_doing(starting ? recovery::Doing::WaitingToStart
                                         : recovery::Doing::Nothing);
    recovery_display_backlight(kPowerNoticeBacklight);
    const int64_t until_us = esp_timer_get_time() + static_cast<int64_t>(wait_s) * 1000000;
    while (true) {
        const int64_t left_min = (until_us - esp_timer_get_time()) / 60000000;
        if (left_min < 0)
            break;
        const std::string left = left_min >= 60 ? std::to_string(left_min / 60) + " h " +
                                                      std::to_string(left_min % 60) + " min"
                                                : std::to_string(left_min) + " min";
        const std::string text =
            why == recovery::WaitReason::Download
                ? "The release to go back to could not be downloaded. Check the WiFi network.\n\n"
                  "Starting HelixScreen again in " +
                      left + "."
                : std::string(starting ? "The power supply is too weak to start HelixScreen. "
                                       : "The power supply is too weak to install an update. ") +
                      "Use a stronger supply, or reinstall over USB.\n\nNext try in " + left + ".";
        show("Recovery", text, RECOVERY_INK_ERROR);
        vTaskDelay(pdMS_TO_TICKS(60 * 1000));
    }
    recovery_install::grant_retry();
    esp_restart();
}

} // namespace

extern "C" void app_main(void) {
    const int crashes = count_crashes();
    esp::start_nvs();
    recovery_display_init();
    show("HelixScreen recovery", "Starting...");
    recovery_display_reveal();

    const esp_partition_t* app = esp::handoff::app_partition();
    if (!app || !esp::handoff::recovery_partition()) {
        show("Recovery", "This flash has no HelixScreen app slot. Reinstall over USB.",
             RECOVERY_INK_ERROR);
        while (true)
            vTaskDelay(portMAX_DELAY);
    }

    const std::optional<esp::handoff::Request> request = esp::handoff::read_request();
    recovery::BootFacts facts;
    facts.request_present = request.has_value();
    facts.request_attempts = request ? esp::handoff::request_attempts() : 0;
    facts.image_verifies = image_verifies(app);
    facts.state = slot_state(app);
    facts.wifi_saved = recovery_wifi::saved();
    facts.crashes = crashes;
    facts.interrupted = recovery::next_interrupted(recovery_install::interrupted(),
                                                   recovery_install::attempt_running(),
                                                   esp_reset_reason() == ESP_RST_BROWNOUT);
    recovery_install::store_interrupted(facts.interrupted);
    recovery_install::set_attempt_running(false);
    facts.retry_granted = recovery_install::take_retry_grant();
    facts.doing = recovery_install::doing();
    facts.reset = reset_cause(esp_reset_reason());
    facts.unconfirmed = recovery_install::unconfirmed();
    facts.other_good_release = recovery::offers_good_record(
        recovery_install::good_record(), recovery_install::good_failures(),
        recovery_install::good_tries(), facts.image_verifies ? app_version(app) : std::string());
    facts.store_failed = recovery_install::write_failed();
    recovery::Plan plan = recovery::plan(facts);
    recovery_install::store_unconfirmed(plan.unconfirmed);
    if (recovery_install::write_failed() && !facts.store_failed) {
        facts.store_failed = true;
        plan = recovery::plan(facts);
    }
    if (facts.store_failed)
        ESP_LOGW(kTag, "NVS writes are failing: no retry and no wait, action %d",
                 static_cast<int>(plan.action));
    ESP_LOGI(kTag,
             "request %d (attempts %d), image %s, state %d, wifi %d, crashes %d, interrupted %d%s, "
             "reset %d, unconfirmed %d%s: action %d%s%s; "
             "heap %u free, %u largest",
             facts.request_present, facts.request_attempts,
             facts.image_verifies ? "verifies" : "does not verify", static_cast<int>(facts.state),
             facts.wifi_saved, facts.crashes, facts.interrupted,
             facts.retry_granted ? " (retry granted)" : "", static_cast<int>(facts.reset),
             facts.unconfirmed, facts.store_failed ? ", NVS writes failing" : "",
             static_cast<int>(plan.action), plan.provision_first ? ", WiFi setup first" : "",
             plan.drop_request ? ", request dropped" : "",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));

    if (plan.drop_request) {
        give_back(*request, recovery::UpdateNotice::Stopped);
        esp::handoff::clear_request();
    }
    if (plan.action == Action::BootMain) {
        if (plan.retry_start)
            show("Recovery", "HelixScreen restarted before it finished starting. Starting it "
                             "again...");
        boot_app();
    }
    if (plan.action == Action::PowerTooWeak)
        wait_for_power_retry(plan.power_wait_s, plan.retry_start, plan.wait_reason);
    // Marked and counted before WiFi and the download, the two biggest loads: an attempt the board
    // dies in counts as well, whatever the reset reason. clear_request() ends the request's count
    // once the install activates.
    recovery_install::set_attempt_running(true);
    recovery_install::set_doing(plan.rollback ? recovery::Doing::RollingBack
                                              : recovery::Doing::Nothing);
    if (plan.action == Action::InstallRequested)
        esp::handoff::note_request_attempt();
    if (!ensure_network(plan.provision_first, plan.portal_allowed)) {
        // The app that asked is still whole: back to it, which tells the user the update did not
        // run. The note names the version, so the request goes now: a start of that app cut
        // short is then a cut start, retried, not a request to install.
        if (!plan.portal_allowed) {
            give_back(*request, recovery::UpdateNotice::NoWifi);
            esp::handoff::clear_request();
            show("Recovery", "The saved WiFi network did not answer. Starting HelixScreen...",
                 RECOVERY_INK_ERROR);
            boot_app();
        }
        show("Recovery", "No WiFi network joined. Restarting...", RECOVERY_INK_ERROR);
        restart_after(5000);
    }
    if (plan.action == Action::InstallRequested) {
        install_requested(*request, app, facts);
        if (recovery::slot_intact(facts))
            boot_app();
    }
    reinstall(app, facts, plan.rollback);
}
