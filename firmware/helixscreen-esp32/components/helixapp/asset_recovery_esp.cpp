// SPDX-License-Identifier: GPL-3.0-or-later

#include "asset_recovery_esp.h"

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_image_source.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "internal_stack_thread.h"
#include "lvgl.h"
#include "mbedtls/sha256.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "system/ota_update.h"
#include "wifi_backend_esp.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

using namespace helix::ota;

constexpr const char* kPartitionLabel = "storage";
// The release names the asset image after the board and the version, beside its app image.
constexpr const char* kImagePrefix = "helixscreen-esp32-ktouch-storage-";
constexpr std::size_t kSectorBytes = 4096;
constexpr std::size_t kChunkBytes = 4096;
// WiFi bring-up, the HTTP client and the partition writes all run on this one thread.
constexpr std::size_t kWorkerStackBytes = 12 * 1024;
constexpr int kWifiJoinWaitMs = 30000;
constexpr EventBits_t kGotIpBit = BIT0;

enum class Phase : int {
    Joining,
    NoNetworkSaved,
    Downloading,
    Waiting,
    Restarting,
    DevBuild,      ///< a dev build's assets are published nowhere
    BadAssetImage, ///< the published image keeps hashing wrong
};

// Only a release build's version names a published asset image (HELIX_IS_RELEASE_BUILD, set by
// the top-level CMakeLists.txt from the release workflow's tag).
constexpr bool kReleaseBuild = HELIX_IS_RELEASE_BUILD != 0;

std::string s_sha256;
uint32_t s_size = 0;
std::atomic<int> s_phase{static_cast<int>(Phase::Joining)};
std::atomic<int> s_percent{0};
std::atomic<int> s_retry_s{0};
EventGroupHandle_t s_net_events = nullptr;

class EspPartitionIo final : public PartitionIo {
  public:
    explicit EspPartitionIo(const esp_partition_t* partition) : partition_(partition) {}

    std::uint64_t size() const override {
        return partition_->size;
    }
    bool erase(std::uint64_t offset, std::uint64_t len, std::string& error) override {
        const esp_err_t err = esp_partition_erase_range(partition_, offset, len);
        if (err != ESP_OK)
            error = std::string("esp_partition_erase_range: ") + esp_err_to_name(err);
        return err == ESP_OK;
    }
    bool write(std::uint64_t offset, const std::uint8_t* data, std::size_t len,
               std::string& error) override {
        const esp_err_t err = esp_partition_write(partition_, offset, data, len);
        if (err != ESP_OK)
            error = std::string("esp_partition_write: ") + esp_err_to_name(err);
        return err == ESP_OK;
    }

  private:
    const esp_partition_t* partition_;
};

const esp_partition_t* storage_partition() {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                    kPartitionLabel);
}

void on_net_event(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_net_events, kGotIpBit);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_net_events, kGotIpBit);
    }
}

// A bare station on the saved network. The app's WiFi backend is not used here: it needs the
// app core that the missing assets keep from starting.
bool join_saved_network() {
    if (nvs_flash_init() != ESP_OK)
        return false;
    std::string ssid, psk;
    if (!helix::wifi_backend_esp_read_stored_credentials(ssid, psk))
        return false;
    s_net_events = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK)
        return false;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &on_net_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_net_event, nullptr);
    wifi_config_t config = {};
    std::strncpy(reinterpret_cast<char*>(config.sta.ssid), ssid.c_str(), sizeof(config.sta.ssid));
    std::strncpy(reinterpret_cast<char*>(config.sta.password), psk.c_str(),
                 sizeof(config.sta.password));
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &config);
    return esp_wifi_start() == ESP_OK && esp_wifi_connect() == ESP_OK;
}

bool running_image_pending_verify() {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

// One fetch of the asset image into the partition: Activated when it is there and verified.
ApplyResult fetch_assets(const esp_partition_t* partition, std::uint8_t* buf) {
    const std::string version = HELIX_VERSION;
    Release release;
    release.tag = "v" + version;
    ImageEntry image{kImagePrefix + release.tag + ".bin", s_sha256, s_size};
    const std::string url = mirror_image_url(CONFIG_HELIX_OTA_MIRROR_URL, release, image);
    spdlog::info("[Assets] fetching {} ({} bytes)", url, s_size);

    s_percent.store(0);
    s_phase.store(static_cast<int>(Phase::Downloading));
    const ProgressFn progress = [](std::uint64_t done, std::uint64_t total) {
        s_percent.store(static_cast<int>(done * 100 / total));
    };
    EspPartitionIo io(partition);
    HeaderLastWriter writer(io, kSectorBytes);
    helix::esp::EspHttpSource source;
    std::string error;
    const ApplyResult result =
        apply_image(image, url, source, writer, buf, kChunkBytes, progress, nullptr, error);
    if (result != ApplyResult::Activated)
        spdlog::error("[Assets] {}: {}: {}", url, describe(result), error);
    return result;
}

[[noreturn]] void roll_back(const RecoveryHistory& history) {
    spdlog::error("[Assets] no matching assets after {} tries; rolling back to the previous app",
                  history.failures);
    esp_ota_mark_app_invalid_rollback_and_reboot();
    // Returns only when there is no previous slot to boot.
    s_phase.store(static_cast<int>(Phase::BadAssetImage));
    for (;;)
        vTaskDelay(portMAX_DELAY);
}

void* recovery_main(void*) {
    const bool pending = running_image_pending_verify();
    RecoveryHistory history;
    RecoveryStep step = next_recovery_step(kReleaseBuild, pending, history);
    if (step.action == RecoveryAction::RollBack)
        roll_back(history);
    if (step.action == RecoveryAction::ReflashOverUsb) {
        spdlog::error("[Assets] the asset partition does not hold this dev build's assets; "
                      "nothing is fetched or erased");
        s_phase.store(static_cast<int>(Phase::DevBuild));
        return nullptr;
    }

    const esp_partition_t* partition = storage_partition();
    auto* buf = static_cast<std::uint8_t*>(
        heap_caps_malloc(kChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!partition || !buf)
        spdlog::error("[Assets] no storage partition or no chunk buffer");
    const bool joined = partition && buf && join_saved_network();
    if (!joined && partition && buf)
        s_phase.store(static_cast<int>(Phase::NoNetworkSaved));

    for (;;) {
        ApplyResult result = ApplyResult::OpenFailed;
        if (joined && (xEventGroupWaitBits(s_net_events, kGotIpBit, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(kWifiJoinWaitMs)) &
                       kGotIpBit)) {
            result = fetch_assets(partition, buf);
            if (result == ApplyResult::Activated) {
                s_phase.store(static_cast<int>(Phase::Restarting));
                spdlog::info("[Assets] asset image verified; restarting");
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
        }
        note_recovery_failure(history, result);
        step = next_recovery_step(kReleaseBuild, pending, history);
        if (step.action == RecoveryAction::RollBack)
            roll_back(history);
        if (step.action == RecoveryAction::ReflashOverUsb) {
            spdlog::error("[Assets] the published asset image hashed wrong {} times; stopping",
                          history.hash_failures);
            s_phase.store(static_cast<int>(Phase::BadAssetImage));
            heap_caps_free(buf);
            return nullptr;
        }
        if (joined) {
            s_retry_s.store(static_cast<int>(step.retry_after_ms / 1000));
            s_phase.store(static_cast<int>(Phase::Waiting));
        }
        vTaskDelay(pdMS_TO_TICKS(step.retry_after_ms));
    }
}

lv_obj_t* s_label = nullptr;
int s_shown_phase = -1;
int s_shown_percent = -1;

} // namespace

extern "C" bool asset_storage_matches(const char* sha256, uint32_t size) {
    const esp_partition_t* partition = storage_partition();
    if (!partition || size == 0 || size > partition->size)
        return false;
    const int64_t start_us = esp_timer_get_time();
    // Read through an internal buffer: the SHA peripheral's DMA reads internal RAM. mbedtls
    // here rather than helix::Sha256Hasher because it runs on that peripheral, and this check
    // is on every boot's path.
    auto* buf = static_cast<unsigned char*>(
        heap_caps_malloc(kChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf)
        return false;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    for (uint32_t offset = 0; rc == 0 && offset < size; offset += kChunkBytes) {
        const uint32_t n = std::min<uint32_t>(kChunkBytes, size - offset);
        rc = esp_partition_read(partition, offset, buf, n) == ESP_OK
                 ? mbedtls_sha256_update(&ctx, buf, n)
                 : -1;
    }
    unsigned char digest[32] = {};
    if (rc == 0)
        rc = mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    heap_caps_free(buf);
    char hex[65];
    for (int i = 0; i < 32; ++i)
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    const bool match = rc == 0 && std::strcmp(hex, sha256) == 0;
    ESP_LOGI("assets", "storage %s the built-in asset image (%u bytes hashed in %lld ms)",
             match ? "matches" : "does NOT match", (unsigned)size,
             (long long)((esp_timer_get_time() - start_us) / 1000));
    return match;
}

extern "C" void asset_recovery_set_image(const char* sha256, uint32_t size) {
    s_sha256 = sha256;
    s_size = size;
}

extern "C" void asset_recovery_ui(void) {
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    s_label = lv_label_create(screen);
    lv_obj_set_width(s_label, LV_PCT(90));
    lv_obj_set_style_text_color(s_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_label);
    asset_recovery_tick();

    const int rc = helix::esp::start_internal_stack_thread("asset_fix", kWorkerStackBytes,
                                                           recovery_main, nullptr);
    if (rc != 0)
        spdlog::error("[Assets] no thread for the asset recovery ({})", rc);
}

extern "C" void asset_recovery_tick(void) {
    const int phase = s_phase.load();
    const int percent = s_percent.load();
    if (phase == s_shown_phase && percent == s_shown_percent)
        return;
    s_shown_phase = phase;
    s_shown_percent = percent;
    char text[192];
    switch (static_cast<Phase>(phase)) {
    case Phase::Joining:
        std::snprintf(text, sizeof(text),
                      "HelixScreen v%s needs its display files.\nJoining WiFi...", HELIX_VERSION);
        break;
    case Phase::NoNetworkSaved:
        std::snprintf(text, sizeof(text),
                      "HelixScreen v%s needs its display files,\nbut no WiFi network is saved.\n"
                      "Reflash over USB to recover.",
                      HELIX_VERSION);
        break;
    case Phase::Downloading:
        std::snprintf(text, sizeof(text),
                      "Downloading display files for v%s\nDo not power off\n\n%d%%", HELIX_VERSION,
                      percent);
        break;
    case Phase::Waiting:
        std::snprintf(text, sizeof(text),
                      "Could not download the display files for v%s.\nTrying again in %d s.",
                      HELIX_VERSION, s_retry_s.load());
        break;
    case Phase::Restarting:
        std::snprintf(text, sizeof(text), "Display files installed. Restarting...");
        break;
    case Phase::DevBuild:
        std::snprintf(text, sizeof(text),
                      "Assets don't match this build:\nreflash storage over USB.");
        break;
    case Phase::BadAssetImage:
        std::snprintf(text, sizeof(text),
                      "The display files for v%s could not be verified.\nReflash over USB.",
                      HELIX_VERSION);
        break;
    }
    lv_label_set_text(s_label, text);
}
