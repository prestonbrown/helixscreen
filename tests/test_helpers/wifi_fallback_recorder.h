// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file wifi_fallback_recorder.h
 * @brief A case's own WiFiManager backend factory, for a manager the case
 *        handed a first backend to.
 *
 * Such a manager asks its factory for one thing: the wpa_supplicant fallback
 * it swaps to after INIT_FAILED. The recorder counts those asks and hands a
 * fallback that counts its starts, so a case sees both the ask and the install
 * without looking inside the manager. The factory is scoped
 * (WiFiManager::ScopedBackendFactory): the previous one is back when the
 * recorder dies, so the recorder has to be alive at the swap it counts. A
 * manager's destructor asks for nothing, so one destroyed after the recorder
 * is gone is fine.
 */

#include "wifi_backend_wpa_supplicant.h"
#include "wifi_manager.h"

#include <memory>

// The fallback exists on the Linux desktop path alone; wifi_manager.cpp
// compiles the swap out elsewhere, under the same guard.
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(ESP_PLATFORM)

namespace helix::test {

class FallbackRecorder {
  public:
    FallbackRecorder() : scope_(counting_factory()) {}

    /// Fallback asks the manager has made.
    int asks() const {
        return asks_;
    }

    /// Starts the manager has given the last fallback it was handed. The
    /// manager owns that backend, so this is meaningful while it lives.
    int starts() const {
        return last_ ? last_->starts : 0;
    }

  private:
    class CountingFallback final : public WifiBackendWpaSupplicant {
      public:
        void start_async() override {
            ++starts;
            WifiBackendWpaSupplicant::start_async();
        }

        int starts = 0;
    };

    WiFiManager::BackendFactory counting_factory() {
        return [this](const WiFiManager&, bool, bool fallback) -> std::unique_ptr<WifiBackend> {
            if (!fallback) {
                return nullptr;
            }
            ++asks_;
            auto backend = std::make_unique<CountingFallback>();
            last_ = backend.get();
            return backend;
        };
    }

    int asks_ = 0;
    CountingFallback* last_ = nullptr;
    // Declared last: installed once the counters exist, and the first to go.
    WiFiManager::ScopedBackendFactory scope_;
};

} // namespace helix::test

#endif
