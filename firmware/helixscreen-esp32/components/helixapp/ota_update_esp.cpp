// SPDX-License-Identifier: GPL-3.0-or-later

#include "ota_update_esp.h"

#include "app_globals.h"
#include "esp_heap_caps.h"
#include "esp_http_image_source.h"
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
#include "sdkconfig.h"
#include "system/ota_update.h"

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
#include <string>

namespace {

using namespace helix::ota;

// The release manifests list this board's images under this key.
constexpr const char* kBoardKey = "esp32-ktouch";
constexpr const char* kChannels[] = {"stable", "beta", "dev"};

// Flash writes disable the cache, so the thread that writes the slot cannot have its stack in
// PSRAM (psram_thread_stack.h). Internal RAM is scarce, so the stack and the chunk buffer exist
// only while an update runs.
constexpr size_t kWorkerStackBytes = 10 * 1024;
constexpr size_t kChunkBytes = 4096;

// The HTTP lane bounds each fetch by its own deadlines; this only stops a lost callback from
// holding the worker forever.
constexpr auto kSmallFetchWait = std::chrono::seconds(90);

std::atomic<bool> s_available{false};
// Whether a print holds the printer, as the UI thread last read it; the install checks it again
// just before it switches the boot slot.
std::atomic<bool> s_job_holds_machine{false};
std::atomic<int> s_requested{-1};
std::atomic<bool> s_running{false};
// Written by the worker once it starts writing the slot; read by the UI thread's poll.
std::atomic<bool> s_installing{false};
std::atomic<int> s_percent{0};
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

class EspOtaSlot final : public SlotWriter {
  public:
    explicit EspOtaSlot(const esp_partition_t* partition) : partition_(partition) {}

    ~EspOtaSlot() override {
        abort();
    }

    bool begin(std::uint64_t image_size, std::string& error) override {
        if (image_size > partition_->size) {
            error = "the image is larger than " + std::string(partition_->label);
            return false;
        }
        // Sequential writes erase each sector as the image reaches it, rather than the whole
        // slot up front.
        const esp_err_t err = esp_ota_begin(partition_, OTA_WITH_SEQUENTIAL_WRITES, &handle_);
        if (err != ESP_OK) {
            error = std::string("esp_ota_begin: ") + esp_err_to_name(err);
            return false;
        }
        open_ = true;
        return true;
    }

    bool write(const std::uint8_t* data, std::size_t len, std::string& error) override {
        const esp_err_t err = esp_ota_write(handle_, data, len);
        if (err != ESP_OK) {
            error = std::string("esp_ota_write: ") + esp_err_to_name(err);
            return false;
        }
        return true;
    }

    bool finish(std::string& error) override {
        open_ = false;
        const esp_err_t err = esp_ota_end(handle_);
        if (err != ESP_OK) {
            error = std::string("esp_ota_end: ") + esp_err_to_name(err);
            return false;
        }
        return true;
    }

    void abort() override {
        if (open_) {
            esp_ota_abort(handle_);
            open_ = false;
        }
    }

    bool activate(std::string& error) override {
        if (s_job_holds_machine.load()) {
            error = "a print started during the download";
            return false;
        }
        const esp_err_t err = esp_ota_set_boot_partition(partition_);
        if (err != ESP_OK) {
            error = std::string("esp_ota_set_boot_partition: ") + esp_err_to_name(err);
            return false;
        }
        return true;
    }

  private:
    const esp_partition_t* partition_;
    esp_ota_handle_t handle_ = 0;
    bool open_ = false;
};

helix::release_signature::ChannelKeys trusted_keys() {
    static const std::string test_key = CONFIG_HELIX_OTA_TEST_PUBKEY;
    if (!test_key.empty())
        return {test_key, test_key};
    return helix::release_signature::kTrustedKeys;
}

// Returns only when the update failed or was refused; a good image restarts the board.
void run_update(const char* channel) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        spdlog::warn("[OTA] the running image is not confirmed yet; refusing to overwrite the "
                     "slot it would roll back to");
        return;
    }
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    if (!next) {
        spdlog::error("[OTA] no inactive app slot");
        return;
    }

    const std::string mirror = CONFIG_HELIX_OTA_MIRROR_URL;
    const std::string manifest_url = channel_manifest_url(mirror, channel);
    std::string manifest, signature, error;
    if (!fetch_small(manifest_url, kMaxManifestBytes, manifest, error) ||
        !fetch_small(manifest_url + ".minisig", kMaxSignatureBytes, signature, error)) {
        spdlog::error("[OTA] {}: {}", manifest_url, error);
        return;
    }

    const Selection sel =
        select_release(manifest, signature, channel, trusted_keys(), HELIX_VERSION, kBoardKey,
                       next->size, DowngradePolicy::Refuse);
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

    const Release& rel = sel.release;
    const std::string url = mirror_image_url(mirror, rel, rel.app);
    spdlog::info("[OTA] installing {} from {} into {} ({} bytes)", rel.version, url, next->label,
                 rel.app.size);

    auto* buf = static_cast<std::uint8_t*>(
        heap_caps_malloc(kChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf) {
        spdlog::error("[OTA] no internal RAM for the {}-byte chunk buffer", kChunkBytes);
        return;
    }
    std::snprintf(s_installing_version, sizeof(s_installing_version), "%s", rel.version.c_str());
    s_percent.store(0);
    s_installing.store(true);
    int last_decile = -1;
    const ProgressFn progress = [&last_decile](std::uint64_t done, std::uint64_t total) {
        s_percent.store(static_cast<int>(done * 100 / total));
        const int decile = static_cast<int>(done * 10 / total);
        if (decile != last_decile) {
            last_decile = decile;
            spdlog::info("[OTA] {}% ({} of {} bytes)", decile * 10, done, total);
        }
    };
    ApplyResult result;
    {
        helix::esp::EspHttpSource source;
        EspOtaSlot slot(next);
        result = apply_image(rel.app, url, source, slot, buf, kChunkBytes, progress, {}, error);
    }
    heap_caps_free(buf);
    spdlog::info("[OTA] worker stack high-water mark: {} bytes free",
                 uxTaskGetStackHighWaterMark(nullptr));

    if (result != ApplyResult::Activated) {
        spdlog::error("[OTA] {} not installed: {}: {}", rel.version, describe(result), error);
        s_installing.store(false);
        return;
    }
    spdlog::info("[OTA] {} verified and set to boot from {}; restarting", rel.version, next->label);
    vTaskDelay(pdMS_TO_TICKS(500));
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

// The full-screen notice an install shows from its first written byte until the restart, or
// until it fails. UI thread only.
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
    const int percent = s_percent.load();
    if (percent == s_notice_percent)
        return;
    s_notice_percent = percent;
    char text[96];
    std::snprintf(text, sizeof(text), "Updating to v%s\nDo not power off\n\n%d%%",
                  s_installing_version, percent);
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

extern "C" void ota_update_request(int channel_index) {
    if (channel_index >= 0 && channel_index < static_cast<int>(std::size(kChannels)))
        s_requested.store(channel_index);
}

extern "C" void ota_update_poll(void) {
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
