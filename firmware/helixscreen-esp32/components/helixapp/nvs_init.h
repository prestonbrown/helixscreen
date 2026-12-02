// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nvs_flash.h"

namespace helix::esp {

/// Starts NVS, reformatting it when it is full or was written by a newer NVS version: the two
/// cases ESP-IDF asks the caller to erase for. Whoever reaches NVS first calls this; a later
/// call finds it started.
inline esp_err_t start_nvs() {
    esp_err_t rc = nvs_flash_init();
    if (rc == ESP_ERR_NVS_NO_FREE_PAGES || rc == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        rc = nvs_flash_erase();
        if (rc == ESP_OK)
            rc = nvs_flash_init();
    }
    return rc;
}

} // namespace helix::esp
