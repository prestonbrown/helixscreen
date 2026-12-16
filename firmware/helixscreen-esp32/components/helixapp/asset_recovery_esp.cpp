// SPDX-License-Identifier: GPL-3.0-or-later

#include "asset_recovery_esp.h"

#include "app_boot.h"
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
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "internal_stack_thread.h"
#include "lvgl.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "nvs_init.h"
#include "ota_update_esp.h"
#include "sdkconfig.h"
#include "system/ota_update.h"
#include "wifi_backend_esp.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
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
    Installed,     ///< verified and written; the UI thread continues the boot
    DevBuild,      ///< a dev build's assets are published nowhere
    BadAssetImage, ///< the published image keeps hashing wrong
    EraseLimit,    ///< too many downloads failed after erasing the partition
};

// Only a release build's version names a published asset image (HELIX_IS_RELEASE_BUILD, set by
// the top-level CMakeLists.txt from the release workflow's tag). A bench build that trusts a test
// key fetches from its test mirror the same way; a release configure refuses that key, so the
// bench path never ships.
constexpr bool kFetchesAssets =
    HELIX_IS_RELEASE_BUILD != 0 || sizeof(CONFIG_HELIX_OTA_TEST_PUBKEY) > 1;

std::string s_sha256;
uint32_t s_size = 0;
std::atomic<int> s_phase{static_cast<int>(Phase::Joining)};
std::atomic<int> s_percent{0};
std::atomic<int> s_retry_s{0};
EventGroupHandle_t s_net_events = nullptr;
esp_netif_t* s_netif = nullptr;
void (*s_continue_boot)(void) = nullptr;

// The recovery history survives a restart, so a power cycle does not reset the limits.
constexpr const char* kNvsNamespace = "helix_assets";
constexpr const char* kNvsHistoryKey = "history";

RecoveryHistory load_history() {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK)
        return {};
    char record[160] = {};
    size_t len = sizeof(record);
    const bool read = nvs_get_str(h, kNvsHistoryKey, record, &len) == ESP_OK;
    nvs_close(h);
    return read ? decode_recovery_history(record, s_sha256) : RecoveryHistory{};
}

// Empty @p record erases the key.
void store_history(const std::string& record) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK)
        return;
    if (record.empty())
        nvs_erase_key(h, kNvsHistoryKey);
    else
        nvs_set_str(h, kNvsHistoryKey, record.c_str());
    nvs_commit(h);
    nvs_close(h);
}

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
    std::string ssid, psk;
    if (!helix::wifi_backend_esp_read_stored_credentials(ssid, psk))
        return false;
    s_net_events = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    s_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (!s_net_events || !s_netif || esp_wifi_init(&init) != ESP_OK)
        return false;
    helix::wifi_backend_esp_keep_driver_config_in_ram();
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &on_net_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_net_event, nullptr);
    wifi_config_t config = {};
    helix::wifi_backend_esp_station_config(config, ssid, psk);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &config);
    return esp_wifi_start() == ESP_OK && esp_wifi_connect() == ESP_OK;
}

// Hands the radio back before the app boots: its WiFi backend brings the station up itself.
void leave_network() {
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &on_net_event);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_net_event);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    if (s_netif) {
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = nullptr;
    }
    if (s_net_events) {
        vEventGroupDelete(s_net_events);
        s_net_events = nullptr;
    }
}

bool running_image_pending_verify() {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

// One fetch of the asset image into the partition: Activated when it is there and verified.
// @p before_erase runs just before the partition is first erased.
ApplyResult fetch_assets(const esp_partition_t* partition, std::uint8_t* buf,
                         const std::function<void()>& before_erase) {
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
    // The partition holds the previous app's assets until the first bytes of a response that
    // declared the right length arrive; a drop after that still costs them, and the previous
    // app fetches its own again after a rollback.
    ApplyOptions options;
    options.require_declared_length = true;
    options.before_begin = before_erase;
    const ApplyResult result =
        apply_image(image, url, source, writer, buf, kChunkBytes, progress, options, error);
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

void log_stack() {
    spdlog::info("[Assets] recovery thread stack high-water mark: {} of {} bytes free",
                 uxTaskGetStackHighWaterMark(nullptr), kWorkerStackBytes);
}

void* recovery_main(void*) {
    const bool pending = running_image_pending_verify();
    // Only a confirmed image's history outlives a restart (keeps_recovery_history).
    const bool keep = keeps_recovery_history(pending);
    // NVS holds the saved network and the recovery history; the app has not started it.
    const bool nvs_ok = helix::esp::start_nvs() == ESP_OK;
    RecoveryHistory history = nvs_ok && keep ? load_history() : RecoveryHistory{};
    const int erases_before = history.erases;
    note_boot(history, esp_reset_reason() == ESP_RST_POWERON);
    if (nvs_ok && keep && history.erases != erases_before)
        store_history(encode_recovery_history(history, s_sha256));
    const auto persist = [&] {
        if (nvs_ok && keep)
            store_history(encode_recovery_history(history, s_sha256));
    };

    RecoveryStep step = next_recovery_step(kFetchesAssets, pending, history);
    if (step.action == RecoveryAction::RollBack)
        roll_back(history);
    if (step.action == RecoveryAction::ReflashOverUsb ||
        step.action == RecoveryAction::EraseLimit) {
        spdlog::error("[Assets] the asset partition does not hold this build's assets and they "
                      "cannot be fetched (failures {}, wrong hashes {}, erases {}); nothing is "
                      "fetched or erased",
                      history.failures, history.hash_failures, history.erases);
        s_phase.store(static_cast<int>(!kFetchesAssets ? Phase::DevBuild
                                       : step.action == RecoveryAction::EraseLimit
                                           ? Phase::EraseLimit
                                           : Phase::BadAssetImage));
        log_stack();
        return nullptr;
    }
    // A history read back from earlier runs can owe a wait before the first fetch.
    if (step.retry_after_ms > 0) {
        s_retry_s.store(static_cast<int>(step.retry_after_ms / 1000));
        s_phase.store(static_cast<int>(Phase::Waiting));
        vTaskDelay(pdMS_TO_TICKS(step.retry_after_ms));
        s_phase.store(static_cast<int>(Phase::Joining));
    }

    const esp_partition_t* partition = storage_partition();
    auto* buf = static_cast<std::uint8_t*>(
        heap_caps_malloc(kChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!partition || !buf)
        spdlog::error("[Assets] no storage partition or no chunk buffer");
    const bool joined = nvs_ok && partition && buf && join_saved_network();
    if (!joined && partition && buf)
        s_phase.store(static_cast<int>(Phase::NoNetworkSaved));

    // Counted and kept before the partition is touched, so a reset during the erase counts.
    // The erase also counts as the attempt's failure, so a reset before its result still backs
    // the next run off.
    bool erased = false;
    const std::function<void()> before_erase = [&] {
        erased = true;
        note_recovery_erase(history);
        persist();
    };
    for (;;) {
        ApplyResult result = ApplyResult::OpenFailed;
        erased = false;
        if (joined && (xEventGroupWaitBits(s_net_events, kGotIpBit, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(kWifiJoinWaitMs)) &
                       kGotIpBit)) {
            result = fetch_assets(partition, buf, before_erase);
            if (result == ApplyResult::Activated) {
                spdlog::info("[Assets] asset image verified; continuing the boot");
                if (nvs_ok)
                    store_history({});
                leave_network();
                heap_caps_free(buf);
                log_stack();
                // The UI thread mounts the assets and boots the app. A restart instead would
                // hand a still-pending image to the bootloader, which marks it aborted and
                // boots the previous slot.
                s_phase.store(static_cast<int>(Phase::Installed));
                return nullptr;
            }
        }
        note_recovery_failure(history, result, erased);
        // A wrong hash is the one failure past the erase worth keeping.
        if (result == ApplyResult::HashMismatch)
            persist();
        step = next_recovery_step(kFetchesAssets, pending, history);
        if (step.action == RecoveryAction::RollBack)
            roll_back(history);
        if (step.action == RecoveryAction::ReflashOverUsb ||
            step.action == RecoveryAction::EraseLimit) {
            spdlog::error("[Assets] stopping after {} wrong hashes and {} erases",
                          history.hash_failures, history.erases);
            s_phase.store(static_cast<int>(step.action == RecoveryAction::EraseLimit
                                               ? Phase::EraseLimit
                                               : Phase::BadAssetImage));
            if (joined)
                leave_network();
            heap_caps_free(buf);
            log_stack();
            return nullptr;
        }
        if (joined) {
            s_retry_s.store(static_cast<int>(step.retry_after_ms / 1000));
            s_phase.store(static_cast<int>(Phase::Waiting));
        }
        vTaskDelay(pdMS_TO_TICKS(step.retry_after_ms));
    }
}

lv_obj_t* s_root = nullptr;
bool s_continued = false;
lv_obj_t* s_label = nullptr;
int s_shown_phase = -1;
int s_shown_percent = -1;

} // namespace

extern "C" bool asset_storage_matches(const char* sha256, uint32_t size) {
    const esp_partition_t* partition = storage_partition();
    if (!partition || size == 0 || size > partition->size)
        return false;
    const int64_t start_us = esp_timer_get_time();
    // Hashed through an internal buffer: the SHA peripheral's DMA reads internal RAM. mbedtls
    // here rather than helix::Sha256Hasher because it runs on that peripheral, and this check
    // is on every boot's path.
    auto* buf = static_cast<unsigned char*>(
        heap_caps_malloc(kChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf)
        return false;
    // The boot splash is up while this runs, and the panel refill reads it from PSRAM
    // through the cache. esp_partition_read turns the cache off for every read, which
    // shows as torn lines; reading through a mapping keeps it on. A mapping the MMU
    // cannot fit falls back to plain reads.
    const void* mapped = nullptr;
    esp_partition_mmap_handle_t map_handle = 0;
    if (esp_partition_mmap(partition, 0, size, ESP_PARTITION_MMAP_DATA, &mapped, &map_handle) !=
        ESP_OK) {
        mapped = nullptr;
        ESP_LOGW("assets", "storage not mappable; hashing with plain reads");
    }
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    for (uint32_t offset = 0; rc == 0 && offset < size; offset += kChunkBytes) {
        const uint32_t n = std::min<uint32_t>(kChunkBytes, size - offset);
        if (mapped)
            std::memcpy(buf, static_cast<const unsigned char*>(mapped) + offset, n);
        else if (esp_partition_read(partition, offset, buf, n) != ESP_OK)
            rc = -1;
        if (rc == 0)
            rc = mbedtls_sha256_update(&ctx, buf, n);
    }
    if (mapped)
        esp_partition_munmap(map_handle);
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

extern "C" void asset_recovery_forget_history(void) {
    if (helix::esp::start_nvs() != ESP_OK)
        return;
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK)
        return;
    // Only a key that is there costs a write.
    if (nvs_erase_key(h, kNvsHistoryKey) == ESP_OK)
        nvs_commit(h);
    nvs_close(h);
}

extern "C" void asset_recovery_set_image(const char* sha256, uint32_t size) {
    s_sha256 = sha256;
    s_size = size;
}

extern "C" void asset_recovery_set_continue(void (*continue_boot)(void)) {
    s_continue_boot = continue_boot;
}

extern "C" void asset_recovery_ui(void) {
    // Its own full-screen object rather than styles on the screen, so the app's shell finds the
    // screen as it would at power-on once this is deleted.
    s_root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    s_label = lv_label_create(s_root);
    lv_obj_set_width(s_label, LV_PCT(90));
    lv_obj_set_style_text_color(s_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(s_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_label);
    asset_recovery_tick();
    // The recovery writes the asset partition: the panel holds this screen from internal RAM.
    ota_update_screen(true);

    const int rc = helix::esp::start_internal_stack_thread("asset_fix", kWorkerStackBytes,
                                                           recovery_main, nullptr);
    if (rc != 0)
        spdlog::error("[Assets] no thread for the asset recovery ({})", rc);
}

extern "C" void asset_recovery_tick(void) {
    if (s_continued) {
        app_boot_tick();
        return;
    }
    const int phase = s_phase.load();
    if (phase == static_cast<int>(Phase::Installed) && s_continue_boot) {
        s_continued = true;
        ota_update_screen(false);
        lv_obj_delete(s_root);
        s_root = nullptr;
        s_label = nullptr;
        s_continue_boot();
        return;
    }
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
    case Phase::Installed:
        std::snprintf(text, sizeof(text), "Display files installed. Starting...");
        break;
    case Phase::EraseLimit:
        std::snprintf(text, sizeof(text),
                      "Downloading the display files for v%s failed too many times.\n"
                      "Unplug the board to try again, or reflash over USB.",
                      HELIX_VERSION);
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
