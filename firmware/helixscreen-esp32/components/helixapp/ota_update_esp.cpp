// SPDX-License-Identifier: GPL-3.0-or-later

#include "ota_update_esp.h"

#include "ui_notification.h"

#include "app_globals.h"
#include "esp_app_desc.h"
#include "esp_http_lane.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_stack_thread.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_handoff.h"
#include "sdkconfig.h"
#include "system/ota_update.h"
#include "system/request_note.h"
#include "trusted_release_keys.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace {

using namespace helix::ota;

// The manifest entry is the one recovery installs from (recovery_handoff.h): `main`, the
// single-slot layout's image (an `app` image is built for the two-slot layout).
using helix::esp::handoff::kBoardKey;
using helix::esp::handoff::kImageKey;
constexpr const char* kChannels[] = {"stable", "beta", "dev"};

// The worker parses the manifest and writes NVS. Flash writes disable the cache, so its stack
// cannot be in PSRAM (psram_thread_stack.h); internal RAM is scarce, so it exists only while a
// check runs. SLH-DSA verification keeps its working state on the stack, about 9 KB measured.
constexpr size_t kWorkerStackBytes = 20 * 1024;

// The HTTP lane bounds each fetch by its own deadlines; this only stops a lost callback from
// holding the worker forever.
constexpr auto kSmallFetchWait = std::chrono::seconds(90);

std::atomic<bool> s_available{false};
// Whether a print holds the printer, as the UI thread last read it; the install checks it again
// just before it switches the boot slot.
std::atomic<bool> s_job_holds_machine{false};
std::atomic<int> s_requested{-1};
std::atomic<bool> s_running{false};
// Written by the worker once it hands the update to recovery; read by the UI thread's poll.
std::atomic<bool> s_installing{false};
char s_installing_version[32];

struct SmallFetch {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string body;
};

// A capped in-memory GET through the HTTP lane, waited for on this thread.
bool fetch_small(const std::string& url, size_t cap, std::string& body, std::string& error) {
    auto state = std::make_shared<SmallFetch>();
    const bool queued = helix::http::EspHttpLane::instance().submit_get(
        url, cap,
        [state](std::string& b) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->body = std::move(b);
            state->ok = true;
            state->done = true;
            state->cv.notify_all();
        },
        [state](const std::string& message) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->body = message;
            state->done = true;
            state->cv.notify_all();
        });
    if (!queued) {
        error = "the HTTP lane is busy";
        return false;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, kSmallFetchWait, [&] { return state->done; })) {
        error = "no answer from " + url;
        return false;
    }
    if (!state->ok) {
        error = state->body;
        return false;
    }
    body = std::move(state->body);
    return true;
}

// Returns only when the update failed or was refused; an update handed to recovery restarts the
// board.
void run_update(const char* channel) {
    if (!helix::esp::handoff::single_slot_layout()) {
        spdlog::error("[OTA] this flash layout has no recovery app; update over USB");
        return;
    }
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        spdlog::warn("[OTA] the running image is not confirmed yet; refusing to replace it");
        return;
    }
    const esp_partition_t* slot = helix::esp::handoff::app_partition();

    const std::string mirror = CONFIG_HELIX_OTA_MIRROR_URL;
    const std::string manifest_url = channel_manifest_url(mirror, channel);
    std::string manifest, minisig, pqsig, error;
    if (!fetch_small(manifest_url, kMaxManifestBytes, manifest, error) ||
        !fetch_small(manifest_url + ".minisig", kMaxSignatureBytes, minisig, error) ||
        !fetch_small(manifest_url + std::string(helix::release_signature::kPqSignatureSuffix),
                     kMaxPqSignatureBytes, pqsig, error)) {
        spdlog::error("[OTA] {}: {}", manifest_url, error);
        return;
    }

    const Selection sel =
        select_release(manifest, {minisig, pqsig}, channel, helix::esp::trusted_release_keys(),
                       HELIX_VERSION, kBoardKey, slot->size, DowngradePolicy::Refuse, kImageKey);
    if (sel.verdict != Verdict::Available) {
        if (sel.verdict == Verdict::BadSignature) {
            spdlog::error("[OTA] {} refused: {}", manifest_url,
                          helix::release_signature::describe(sel.signature));
        } else {
            spdlog::info("[OTA] {} on {}: {} (installed {}, served {})", kBoardKey, channel,
                         describe(sel.verdict), HELIX_VERSION, sel.release.version);
        }
        return;
    }
    if (s_job_holds_machine.load()) {
        spdlog::warn("[OTA] a print started during the check; not restarting");
        return;
    }

    const Release& rel = sel.release;
    helix::esp::handoff::Request request;
    request.channel = channel;
    request.version = rel.version;
    request.sha256 = rel.app.sha256;
    request.size = rel.app.size;
    request.allow_downgrade = sel.downgrade;
    if (!helix::esp::handoff::write_request(request) || !helix::esp::handoff::select_recovery()) {
        spdlog::error("[OTA] could not hand {} to the recovery app", rel.version);
        helix::esp::handoff::clear_request();
        return;
    }
    std::snprintf(s_installing_version, sizeof(s_installing_version), "%s", rel.version.c_str());
    s_installing.store(true);
    spdlog::info("[OTA] {} on {}: restarting into the recovery app to install it", rel.version,
                 channel);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

void* worker_main(void* arg) {
    const int index = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    run_update(kChannels[index]);
    s_running.store(false);
    return nullptr;
}

bool start_worker(int index) {
    const int rc = helix::esp::start_internal_stack_thread(
        "ota", kWorkerStackBytes, worker_main,
        reinterpret_cast<void*>(static_cast<intptr_t>(index)));
    if (rc != 0) {
        spdlog::error("[OTA] no thread for the update ({}): internal RAM is short", rc);
        return false;
    }
    return true;
}

// The full-screen notice shown from the handoff until the restart. UI thread only.
lv_obj_t* s_notice = nullptr;
lv_obj_t* s_notice_label = nullptr;
int s_notice_percent = -1;

void show_install_notice() {
    s_notice = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_notice);
    lv_obj_set_size(s_notice, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_notice, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_notice, LV_OPA_COVER, 0);
    lv_obj_set_clickable(s_notice, true); // swallows taps meant for the UI below
    s_notice_label = lv_label_create(s_notice);
    lv_obj_set_style_text_color(s_notice_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_notice_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(s_notice_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_notice_label);
    s_notice_percent = -1;
    ota_update_screen(true);
}

void update_install_notice() {
    if (s_notice_percent == 0)
        return;
    s_notice_percent = 0;
    char text[96];
    std::snprintf(text, sizeof(text), "Updating to v%s\nRestarting into the updater",
                  s_installing_version);
    lv_label_set_text(s_notice_label, text);
}

void hide_install_notice() {
    ota_update_screen(false);
    lv_obj_delete_async(s_notice);
    s_notice = nullptr;
    s_notice_label = nullptr;
}

} // namespace

namespace {
void (*s_screen_hook)(bool) = nullptr;
} // namespace

extern "C" void ota_update_set_screen_hook(void (*hook)(bool update_screen_up)) {
    s_screen_hook = hook;
}

extern "C" void ota_update_screen(bool up) {
    if (s_screen_hook)
        s_screen_hook(up);
}

extern "C" void ota_update_set_available(bool available) {
    s_available.store(available);
}

extern "C" bool ota_update_running(void) {
    return s_running.load();
}

extern "C" void ota_update_request(int channel_index) {
    if (channel_index >= 0 && channel_index < static_cast<int>(std::size(kChannels)))
        s_requested.store(channel_index);
}

namespace {
std::mutex s_unserved_mutex;
std::string s_unserved_version;
helix::recovery::UnservedText s_unserved_text;
} // namespace

extern "C" void ota_update_take_unserved(void) {
    using helix::recovery::UpdateNotice;
    const auto request = helix::esp::handoff::read_request();
    const helix::recovery::UnservedRequest unserved = helix::recovery::unserved_request(
        helix::esp::handoff::read_request_note(),
        request ? std::optional<std::string>(request->version) : std::nullopt,
        esp_app_get_description()->version);
    helix::esp::handoff::clear_request_note();
    if (unserved.notice == UpdateNotice::None)
        return;
    const char* why = unserved.notice == UpdateNotice::NoWifi ? "recovery could not join WiFi"
                      : unserved.notice == UpdateNotice::NoRelease
                          ? "recovery could not fetch or verify the release"
                      : unserved.notice == UpdateNotice::RolledBack
                          ? "recovery rolled it back: its starts kept browning out"
                          : "recovery stopped";
    spdlog::warn("[OTA] the update to {} did not stay: {}", unserved.version, why);
    const helix::recovery::UnservedText text = helix::recovery::unserved_text(unserved.notice);
    std::lock_guard<std::mutex> lock(s_unserved_mutex);
    s_unserved_version = unserved.version;
    s_unserved_text = text;
}

extern "C" void ota_update_poll(void) {
    {
        std::lock_guard<std::mutex> lock(s_unserved_mutex);
        if (s_unserved_text.message) {
            const std::string message =
                fmt::format(fmt::runtime(lv_tr(s_unserved_text.message)), s_unserved_version);
            ui_notification_warning_sticky(message.c_str(), lv_tr(s_unserved_text.detail));
            s_unserved_text = {};
        }
    }
    if (s_installing.load()) {
        if (!s_notice)
            show_install_notice();
        update_install_notice();
    } else if (s_notice) {
        hide_install_notice();
    }
    if (s_available.load())
        s_job_holds_machine.store(
            job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    const int index = s_requested.exchange(-1);
    if (index < 0)
        return;
    if (!s_available.load()) {
        spdlog::warn("[OTA] refused: the app is not running (asset recovery)");
        return;
    }
    if (s_job_holds_machine.load()) {
        spdlog::warn("[OTA] refused: the printer is in a job");
        return;
    }
    if (s_running.exchange(true)) {
        spdlog::warn("[OTA] an update is already running");
        return;
    }
    spdlog::info("[OTA] checking the {} channel", kChannels[index]);
    if (!start_worker(index))
        s_running.store(false);
}
