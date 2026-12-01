// SPDX-License-Identifier: GPL-3.0-or-later

#include "ota_update_esp.h"

#include "app_globals.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_http_lane.h"
#include "esp_ota_ops.h"
#include "esp_pthread.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "sdkconfig.h"
#include "system/ota_update.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <pthread.h>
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

constexpr int kHttpTimeoutMs = 15000;
// One read waits this long; a body that delivers nothing for kStallMs fails.
constexpr int kReadTimeoutMs = 5000;
constexpr int64_t kStallMs = 20000;
// The HTTP lane bounds each fetch by its own deadlines; this only stops a lost callback from
// holding the worker forever.
constexpr auto kSmallFetchWait = std::chrono::seconds(90);

std::atomic<int> s_requested{-1};
std::atomic<bool> s_running{false};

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

class EspHttpSource final : public ImageSource {
  public:
    ~EspHttpSource() override {
        if (client_) {
            esp_http_client_close(client_);
            esp_http_client_cleanup(client_);
        }
    }

    bool open(const std::string& url, std::int64_t& content_length, std::string& error) override {
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = kHttpTimeoutMs;
        config.method = HTTP_METHOD_GET;
        client_ = esp_http_client_init(&config);
        if (!client_) {
            error = "esp_http_client_init failed";
            return false;
        }
        const esp_err_t err = esp_http_client_open(client_, 0);
        if (err != ESP_OK) {
            error = std::string("esp_http_client_open: ") + esp_err_to_name(err);
            return false;
        }
        const int64_t length = esp_http_client_fetch_headers(client_);
        const int status = esp_http_client_get_status_code(client_);
        if (status != 200) {
            error = "HTTP " + std::to_string(status);
            return false;
        }
        if (esp_http_client_is_chunked_response(client_)) {
            content_length = -1;
        } else if (length < 0) {
            error = "no response headers";
            return false;
        } else {
            content_length = length;
        }
        esp_http_client_set_timeout_ms(client_, kReadTimeoutMs);
        return true;
    }

    int read(std::uint8_t* buf, std::size_t len) override {
        const int64_t start = esp_timer_get_time() / 1000;
        while (true) {
            const int n =
                esp_http_client_read(client_, reinterpret_cast<char*>(buf), static_cast<int>(len));
            if (n >= 0)
                return n;
            if (n != -ESP_ERR_HTTP_EAGAIN || esp_timer_get_time() / 1000 - start > kStallMs)
                return -1;
        }
    }

  private:
    esp_http_client_handle_t client_ = nullptr;
};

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
    int last_decile = -1;
    const ProgressFn progress = [&last_decile](std::uint64_t done, std::uint64_t total) {
        const int decile = static_cast<int>(done * 10 / total);
        if (decile != last_decile) {
            last_decile = decile;
            spdlog::info("[OTA] {}% ({} of {} bytes)", decile * 10, done, total);
        }
    };
    ApplyResult result;
    {
        EspHttpSource source;
        EspOtaSlot slot(next);
        result =
            apply_image(rel.app, url, source, slot, buf, kChunkBytes, progress, nullptr, error);
    }
    heap_caps_free(buf);
    spdlog::info("[OTA] worker stack high-water mark: {} bytes free",
                 uxTaskGetStackHighWaterMark(nullptr));

    if (result != ApplyResult::Activated) {
        spdlog::error("[OTA] {} not installed: {}: {}", rel.version, describe(result), error);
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
    esp_pthread_cfg_t saved{};
    const bool had_cfg = esp_pthread_get_cfg(&saved) == ESP_OK;
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = kWorkerStackBytes;
    cfg.stack_alloc_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    cfg.inherit_cfg = false;
    cfg.thread_name = "ota";
    esp_pthread_set_cfg(&cfg);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int rc = pthread_create(&thread, &attr, worker_main,
                                  reinterpret_cast<void*>(static_cast<intptr_t>(index)));
    pthread_attr_destroy(&attr);

    if (had_cfg) {
        esp_pthread_set_cfg(&saved);
    } else {
        const esp_pthread_cfg_t def = esp_pthread_get_default_config();
        esp_pthread_set_cfg(&def);
    }
    if (rc != 0) {
        spdlog::error("[OTA] no thread for the update ({}): internal RAM is short", rc);
        return false;
    }
    return true;
}

} // namespace

extern "C" void ota_update_request(int channel_index) {
    if (channel_index >= 0 && channel_index < static_cast<int>(std::size(kChannels)))
        s_requested.store(channel_index);
}

extern "C" void ota_update_poll(void) {
    const int index = s_requested.exchange(-1);
    if (index < 0)
        return;
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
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
