// SPDX-License-Identifier: GPL-3.0-or-later
//
// The K-Touch recovery app, in the `factory` partition. The bootloader starts it when otadata is
// blank (a fresh USB flash, or the HelixScreen app handing off an update) and when the app in
// ota_0 failed to start or gave up on itself. It decides what to do with the shared rules in
// include/system/recovery_plan.h, sets up WiFi when there is none, installs a release into ota_0
// from the signed channel manifest, and restarts into it.

#include "esp_app_desc.h"
#include "esp_flash_partitions.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_init.h"
#include "recovery_display.h"
#include "recovery_handoff.h"
#include "recovery_install.h"
#include "recovery_wifi.h"
#include "system/recovery_plan.h"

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

[[noreturn]] void restart_after(int ms) {
    vTaskDelay(pdMS_TO_TICKS(ms));
    esp_restart();
}

[[noreturn]] void boot_app() {
    if (!recovery_install::select_app()) {
        show("Recovery", "Could not select the HelixScreen app. Retrying in a minute.",
             RECOVERY_INK_ERROR);
        restart_after(kRetryMs);
    }
    show("Starting HelixScreen", "");
    restart_after(500);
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

// Returns once the board is on a network. A saved network that will not answer is retried, then
// the setup portal opens, so a changed password can be fixed from the screen's side.
void ensure_network(bool provision_first) {
    recovery_wifi::init();
    if (!provision_first) {
        for (int attempt = 1; attempt <= kJoinAttempts; ++attempt) {
            show("Recovery", "Joining WiFi...");
            std::string error;
            if (recovery_wifi::connect_saved(kJoinTimeoutMs, error))
                return;
            ESP_LOGW(kTag, "join %d/%d: %s", attempt, kJoinAttempts, error.c_str());
        }
    }
    recovery_wifi::run_portal(show_portal);
}

bool install_release(const ota::Release& release) {
    show("Installing HelixScreen",
         "Installing v" + release.version + ". Do not power off the screen.");
    show_progress(0);
    std::string error;
    if (recovery_install::install(release, show_progress, error))
        return true;
    ESP_LOGE(kTag, "install %s: %s", release.version.c_str(), error.c_str());
    show("Install failed", "v" + release.version + ": " + error + "\n\nRetrying in a minute.",
         RECOVERY_INK_ERROR);
    return false;
}

// The release the HelixScreen app asked for, and only that image: the channel must still serve the
// version, sha256 and size the request pins. Returns when the request is void (the channel serves
// something else, or no update), so the caller decides what ota_0 needs.
void install_requested(const esp::handoff::Request& request, const esp_partition_t* app,
                       bool app_verifies) {
    const std::string running = app_verifies ? app_version(app) : std::string("0.0.0");
    // The app that asked was running and confirmed: the release recovery last installed is good.
    const auto installed = recovery_install::installed_record();
    if (installed && installed->version == running) {
        recovery_install::promote_installed();
        recovery_install::clear_retries();
    }
    show("Updating HelixScreen", "Checking the " + request.channel + " channel...");
    std::string error;
    const std::optional<ota::Selection> sel = recovery_install::select_from_channel(
        request.channel, running,
        request.allow_downgrade ? ota::DowngradePolicy::AllowConfirmed
                                : ota::DowngradePolicy::Refuse,
        error);
    if (!sel) {
        // The manifest never arrived: keep the request and try again.
        show("Updating HelixScreen", error + "\n\nRetrying in a minute.", RECOVERY_INK_ERROR);
        restart_after(kRetryMs);
    }
    if (sel->verdict == ota::Verdict::Available &&
        !recovery::served_is_requested(sel->release, request.version, request.sha256,
                                       request.size)) {
        error = request.channel + " serves v" + sel->release.version + " (" +
                sel->release.app.sha256.substr(0, 12) + "), not the requested v" + request.version +
                " (" + request.sha256.substr(0, 12) + ")";
    } else if (sel->verdict == ota::Verdict::Available) {
        if (install_release(sel->release)) {
            esp::handoff::clear_request();
            boot_app();
        }
        restart_after(kRetryMs);
    }
    ESP_LOGW(kTag, "request for %s void: %s", request.version.c_str(), error.c_str());
    esp::handoff::clear_request();
}

[[noreturn]] void reinstall(const esp_partition_t* app, bool app_verifies, SlotState state) {
    // A version that started and failed is not offered again unless nothing else is. An image
    // that does not verify (a cut mid-install, or bad flash) failed nothing.
    const bool failed_start = state == SlotState::Aborted || state == SlotState::Invalid;
    const std::string failed = app_verifies && failed_start ? app_version(app) : std::string();
    if (!failed.empty())
        show("Recovery",
             "HelixScreen v" + failed + " did not start. Finding a release to install...");
    else
        show("Recovery", "Finding a release to install...");

    std::vector<recovery::ChannelHead> heads;
    std::map<std::string, ota::Release> releases;
    bool any_answered = false;
    for (const std::string& channel : recovery::reinstall_channels(esp::handoff::saved_channel())) {
        std::string error;
        const std::optional<ota::Selection> sel = recovery_install::select_from_channel(
            channel, "0.0.0", ota::DowngradePolicy::AllowConfirmed, error);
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

    const auto good = recovery_install::good_record();
    const recovery::ReinstallChoice choice =
        recovery::choose_reinstall(good, failed, heads, recovery_install::retries_for(failed));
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
                 : "HelixScreen v" + failed + " did not start, and no other release is available." +
                       "\n\nRetrying in an hour, or reinstall over USB.",
             RECOVERY_INK_ERROR);
        restart_after(kGiveUpRetryMs);
    }
    if (!failed.empty() && release.version == failed)
        recovery_install::note_retry(failed);
    if (install_release(release))
        boot_app();
    restart_after(kRetryMs);
}

} // namespace

extern "C" void app_main(void) {
    esp::start_nvs();
    recovery_display_init();
    show("HelixScreen recovery", "Starting...");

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
    facts.image_verifies = image_verifies(app);
    facts.state = slot_state(app);
    facts.wifi_saved = recovery_wifi::saved();
    const recovery::Plan plan = recovery::plan(facts);
    ESP_LOGI(kTag, "request %d, image %s, state %d, wifi %d: action %d%s", facts.request_present,
             facts.image_verifies ? "verifies" : "does not verify", static_cast<int>(facts.state),
             facts.wifi_saved, static_cast<int>(plan.action),
             plan.provision_first ? ", WiFi setup first" : "");

    if (plan.action == Action::BootMain && !plan.provision_first)
        boot_app();
    ensure_network(plan.provision_first);
    if (plan.action == Action::BootMain)
        boot_app();
    if (plan.action == Action::InstallRequested) {
        install_requested(*request, app, facts.image_verifies);
        if (facts.image_verifies && facts.state != SlotState::Aborted &&
            facts.state != SlotState::Invalid)
            boot_app();
    }
    reinstall(app, facts.image_verifies, facts.state);
}
