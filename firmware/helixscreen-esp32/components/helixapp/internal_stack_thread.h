// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "esp_heap_caps.h"
#include "esp_pthread.h"

#include <cstddef>
#include <pthread.h>

namespace helix::esp {

/// Starts @p fn(@p arg) on a detached pthread whose @p stack_bytes stack is internal RAM, and
/// returns pthread_create's result. A thread that erases or writes flash needs this: the flash
/// operation disables the cache a PSRAM stack sits behind (psram_thread_stack.h). It is a
/// pthread rather than a bare task because the app core's logging asks std::this_thread for its
/// id, and ESP-IDF frees a detached pthread's stack when its function returns.
inline int start_internal_stack_thread(const char* name, std::size_t stack_bytes,
                                       void* (*fn)(void*), void* arg) {
    esp_pthread_cfg_t saved{};
    const bool had_cfg = esp_pthread_get_cfg(&saved) == ESP_OK;
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = stack_bytes;
    cfg.stack_alloc_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    cfg.inherit_cfg = false;
    cfg.thread_name = name;
    esp_pthread_set_cfg(&cfg);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int rc = pthread_create(&thread, &attr, fn, arg);
    pthread_attr_destroy(&attr);

    // esp_pthread's cfg is per calling thread and sticky; put the caller's back.
    if (had_cfg) {
        esp_pthread_set_cfg(&saved);
    } else {
        const esp_pthread_cfg_t def = esp_pthread_get_default_config();
        esp_pthread_set_cfg(&def);
    }
    return rc;
}

} // namespace helix::esp
