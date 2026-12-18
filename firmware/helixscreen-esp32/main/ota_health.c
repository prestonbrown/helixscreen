// SPDX-License-Identifier: GPL-3.0-or-later
#include "ota_health.h"

#include "app_boot.h"
#include "asset_recovery_esp.h"
#include "board_display.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "ota_update_esp.h"
#include "recovery_handoff_c.h"
#include "sdkconfig.h"

#include <stdlib.h>

static const char* TAG = "ota";

static bool s_assets_ready = true;

void ota_health_set_assets_ready(bool ready) {
    s_assets_ready = ready;
}

static bool running_image_pending(void) {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

void ota_health_hold_backlight_until_confirmed(void) {
    if (running_image_pending()) {
        ESP_LOGI(TAG, "unconfirmed start: backlight held to %u%% until the confirm",
                 (unsigned)app_boot_supply_cap_percent());
        board_display_hold(app_boot_supply_cap_percent());
    }
}

void ota_health_confirm(bool restart_follows) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_app_desc_t* desc = esp_app_get_description();
    ESP_LOGI(TAG, "running slot=%s version=%s", running->label, desc->version);

    // Matching assets end whatever stop the recovery history caused, and a later app never
    // inherits its count. A healthy app also reports an update recovery gave back, then drops any
    // install request it left behind. Here rather than at the boot check: NVS starts after the
    // boot's internal-RAM gates have passed.
    if (s_assets_ready) {
        asset_recovery_forget_history();
        if (!restart_follows) {
            ota_update_take_unserved();
            recovery_handoff_clear_request();
        }
    }
    if (!running_image_pending()) {
        return;
    }
#if CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM
    // A bench build that stands in for one that fails to start: the bootloader marks the
    // still-pending image aborted at the reset and falls back to the recovery app.
    ESP_LOGE(TAG, "bench: aborting before the confirm");
    abort();
#endif
    if (!s_assets_ready) {
        ESP_LOGW(TAG, "OTA image left pending: its assets are not mounted yet");
        return;
    }
    ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    ESP_LOGI(TAG, "OTA image confirmed valid (rollback cancelled)");
    board_display_release_hold();
}

void ota_health_assets_unusable(void) {
    if (!running_image_pending()) {
        ESP_LOGE(TAG, "assets do not mount and the image is already confirmed");
        return;
    }
    ESP_LOGE(TAG, "assets do not mount; giving the board back to the recovery app");
    esp_ota_mark_app_invalid_rollback_and_reboot();
}
