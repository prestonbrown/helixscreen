// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nvs_flash.h"

#include <mutex>

namespace helix::esp {

/// Starts NVS, reformatting it when it is full or was written by a newer NVS version: the two
/// cases ESP-IDF asks the caller to erase for. Runs once, whichever thread gets here first (the
/// WiFi bring-up and the health check can arrive together); every caller waits for it and gets
/// its result. A mutex rather than std::call_once: ESP-IDF's pthread_once returns at once to a
/// caller that arrives while another thread is still running the init.
inline esp_err_t start_nvs() {
    static std::mutex lock;
    static bool started = false;
    static esp_err_t result = ESP_FAIL;
    const std::lock_guard<std::mutex> hold(lock);
    if (!started) {
        esp_err_t rc = nvs_flash_init();
        if (rc == ESP_ERR_NVS_NO_FREE_PAGES || rc == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            rc = nvs_flash_erase();
            if (rc == ESP_OK)
                rc = nvs_flash_init();
        }
        result = rc;
        started = true;
    }
    return result;
}

} // namespace helix::esp
