// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen ESP32 target — entry point.
// Boot order: UI pthread (created FIRST) → panel + boot splash → asset check and
// storage mount → LVGL + the real shell → network. Everything after the pthread
// runs on it (boot_ui below), so the splash shows before anything else is read or
// started, and the boot's two internal-DRAM allocation gates (40KB UI stack, then
// the 32KB RGB bounce DMA in board_display_init) stay ahead of WiFi. Fitting both
// also required moving the app core's large statics to PSRAM (see lvgl_glue.c /
// sdkconfig.defaults) — ordering alone wasn't enough; the internal-DRAM demand
// simply exceeded the free budget.

#include "app_boot.h"
#include "asset_image_id.h"
#include "asset_recovery_esp.h"
#include "board_display.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "ktouch.h"
#include "lvgl_glue.h"
#include "ota_health.h"
#include "ota_update_esp.h"
#include "sdkconfig.h"
#include "storage_mount.h"

#if CONFIG_HELIX_NET_HIL
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// Defined in net_hil.cpp (Plan 3 Task 10). Test-only network HIL scenario,
// disabled by default — see main/Kconfig.projbuild.
extern void net_hil_start(void);

static void net_hil_task(void* arg) {
    (void)arg;
    net_hil_start();
    vTaskDelete(NULL);
}
#endif

static const char* TAG = "helixscreen";

// Defined in the helixnet component. Referenced (never called) so the linker
// keeps the EspMoonrakerClient in the image; the real transport is wired into
// MoonrakerManager's ESP arm from the app core (app_boot.cpp).
extern void helixnet_link_probe(void);
static void (*volatile s_helixnet_keep)(void) = helixnet_link_probe;

// Assets (/assets, read-only frogfs) and config (/config, writable LittleFS) must be mounted
// before the UI reads them. Fatal-ish: the shell boots off /assets, so a failure here is loud
// rather than a silent missing file later. Assets that hash right and still do not mount mean
// this app cannot read its own image.
static void mount_storage(void) {
    esp_err_t storage_err = storage_mount();
    if (storage_err != ESP_OK) {
        ESP_LOGE(TAG, "storage_mount failed: %s (asset/config storage unavailable)",
                 esp_err_to_name(storage_err));
    }
    ota_health_set_assets_ready(storage_assets_mounted());
    if (!storage_assets_mounted()) {
        ota_health_assets_unusable();
    }
    ota_update_set_available(true);
}

// The recovery screen wrote and verified this app's assets: mount them and boot the app on the
// UI thread, as a power-on with matching assets would, and confirm a pending image. Restarting
// before the confirm would hand the bootloader a still-pending image, which it marks aborted,
// booting the previous slot. Once confirmed, restart: this run brought WiFi up and down before
// the shell, and the internal RAM it left fragmented can refuse the connect thread's stack,
// which nothing in this run recovers from. The next boot finds the assets matching, and reports
// an update recovery gave back: this run restarts before it could.
static void continue_boot_after_assets(void) {
    mount_storage();
    app_boot_ui();
    ota_health_confirm(true);
    ESP_LOGI(TAG, "assets installed and the app confirmed; restarting into a clean boot");
    esp_restart();
}

// The UI thread's first build step, after the panel shows the splash. The asset
// partition has no A/B twin, so it must hold exactly the image this app was built
// beside. When it does not, nothing on it is mounted or read: the recovery screen
// fetches the right image and then boots the app in this same run
// (continue_boot_after_assets).
static void (*s_boot_tick)(void);

static void boot_ui(void) {
    bool assets_match = true;
#if CONFIG_HELIX_ASSET_CHECK
    assets_match = asset_storage_matches(HELIX_ASSET_SHA256, HELIX_ASSET_SIZE);
#endif
    if (!assets_match) {
        ota_health_set_assets_ready(false);
        asset_recovery_set_image(HELIX_ASSET_SHA256, HELIX_ASSET_SIZE);
        asset_recovery_set_continue(continue_boot_after_assets);
        // No settings are read here to keep a run of supply resets in, so any supply reset
        // caps the screen that brings WiFi up for the download. The splash already lit at
        // this level (lvgl_glue), so nothing on the panel changes.
        board_display_set_ceiling(app_boot_supply_ceiling_without_streak());
        s_boot_tick = asset_recovery_tick;
        asset_recovery_ui();
        return;
    }

    mount_storage();

#if CONFIG_HELIX_NET_HIL
    // Network bring-up runs in its own task: the UI must come up
    // unconditionally, never behind WiFi — association without DHCP (weak RSSI,
    // dead AP, wrong creds) otherwise leaves the device on a black screen
    // indefinitely.
    xTaskCreate(net_hil_task, "net_hil_start", 8192, NULL, 5, NULL);
#endif

    s_boot_tick = app_boot_tick;
    app_boot_ui();
}

static void boot_tick(void) {
    s_boot_tick();
}

void app_main(void) {
    (void)s_helixnet_keep;
    const esp_partition_t* running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "helixscreen-esp32 booting from partition '%s' @ 0x%08" PRIx32, running->label,
             running->address);

    // An update's first start, the heaviest: its WiFi and asset writes run with the panel
    // held at the supply cap until the OTA confirm (ota_health_confirm), the splash included.
    ota_health_hold_backlight_until_confirmed();

    // The UI pthread brings up the panel and draws the boot splash first, then runs
    // boot_ui. Creating it before any other sizeable allocation keeps the boot's
    // internal-DRAM gates (pthread stack, then the RGB bounce DMA) ahead of WiFi
    // (see lvgl_glue.h).
    lvgl_glue_start(boot_ui, boot_tick);
}
