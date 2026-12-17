// SPDX-License-Identifier: GPL-3.0-or-later
// IDF's default second-stage bootloader entry, plus one step: when the selected slot is the
// staging slot (the last app partition) and it holds a compressed image, bootloader_support_plus
// unpacks it into ota_0, points otadata at ota_0 and returns ota_0. Any other slot boots as usual.

#include "bootloader_common.h"
#include "bootloader_custom_ota.h"
#include "bootloader_init.h"
#include "bootloader_utility.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char* TAG = "boot";

static int select_partition_number(bootloader_state_t* bs) {
    if (!bootloader_utility_load_partition_table(bs)) {
        ESP_LOGE(TAG, "load partition table error!");
        return INVALID_INDEX;
    }
    return bootloader_utility_get_selected_boot_partition(bs);
}

void __attribute__((noreturn)) call_start_cpu0(void) {
    if (bootloader_init() != ESP_OK) {
        bootloader_reset();
    }
#ifdef CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP
    bootloader_utility_load_boot_image_from_deep_sleep();
#endif
    bootloader_state_t bs = {0};
    int boot_index = select_partition_number(&bs);
    if (boot_index == INVALID_INDEX) {
        bootloader_reset();
    }
    boot_index = bootloader_custom_ota_main(&bs, boot_index);
    bootloader_utility_load_boot_image(&bs, boot_index);
}

// Newlib needs a global reent; IDF 5.x always links newlib.
struct _reent* __getreent(void) {
    return _GLOBAL_REENT;
}
