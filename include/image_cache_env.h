// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/update_queue.h"
#include "lvgl/src/core/lv_global.h" // img_cache: no public reader of its size
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"
#include "lvgl/src/misc/cache/lv_cache.h"
#include "memory_monitor.h"
#include "memory_utils.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace helix {

/// Largest HELIX_IMAGE_CACHE_KB honoured: 64 MB of decoded images, the same bound the
/// launcher applies to helixscreen.env. A value exported by a shell or a unit file reaches
/// the app without that check.
constexpr long kImageCacheMaxKb = 65536;

/// The decoded-image cache a good-tier board gets when HELIX_IMAGE_CACHE_KB is unset.
/// It holds the images the heaviest screens redraw together: a 536x790 printer PNG
/// (1.7 MB decoded), a four-lane unit drawing (14 layers, 4.9 MB) and a page of
/// file thumbnails.
constexpr long kImageCacheGoodTierKb = 8192;

/// LVGL image cache size in bytes for HELIX_IMAGE_CACHE_KB=kb: 0 for none, at most
/// kImageCacheMaxKb. Uncapped, kb * 1024 wraps a uint32_t above 4194303 KB.
inline uint32_t image_cache_bytes(long kb) {
    if (kb <= 0) {
        return 0;
    }
    const long capped = kb > kImageCacheMaxKb ? kImageCacheMaxKb : kb;
    return static_cast<uint32_t>(capped) * 1024u;
}

/// The cache this board gets while memory is not under pressure: HELIX_IMAGE_CACHE_KB
/// when set (`env_kb`), else kImageCacheGoodTierKb on the good tier and none below it.
inline uint32_t image_cache_budget_bytes(std::optional<long> env_kb, const MemoryInfo& mem) {
    if (env_kb) {
        return image_cache_bytes(*env_kb);
    }
    return mem.is_good_device() ? image_cache_bytes(kImageCacheGoodTierKb) : 0;
}

/// The cache to hold at `level`: the whole budget until memory pressure reaches a
/// warning, none from there on.
inline uint32_t image_cache_bytes_at(uint32_t budget, MemoryPressureLevel level) {
    return level >= MemoryPressureLevel::warning ? 0 : budget;
}

/// Forgets LVGL's decoded copy of the file at `lvgl_path` ("A:..."), on the main thread, so
/// the next draw reads what is on disk now. LVGL keys the copy by path alone: a file
/// rewritten under the same path keeps showing the old pixels until this runs. Call it
/// from the thread that rewrote the file; it queues itself when that is not the main one,
/// ahead of any callback queued after it.
inline void drop_decoded_image(std::string lvgl_path) {
    ui::run_on_main("drop_decoded_image", [path = std::move(lvgl_path)]() {
        if (lv_is_initialized()) {
            lv_image_cache_drop(path.c_str());
        }
    });
}

/// Sets LVGL's decoded-image cache to `bytes`. Shrinking it frees what no longer fits
/// at once, so the memory comes back when pressure asks for it, not at the next
/// insert. Main thread only.
void apply_image_cache_bytes(uint32_t bytes);

/// The size LVGL's decoded-image cache holds right now: 0 while it is off or emptied
/// under memory pressure.
inline uint32_t image_cache_max_bytes() {
    return static_cast<uint32_t>(lv_cache_get_max_size(LV_GLOBAL_DEFAULT()->img_cache, nullptr));
}

/// Keeps LVGL's decoded-image cache at its budget, emptied while memory is under
/// pressure. Main thread only.
class ImageCacheGovernor {
  public:
    explicit ImageCacheGovernor(uint32_t budget) : budget_(budget) {}

    ~ImageCacheGovernor() {
        if (watched_) {
            watched_->remove_pressure_responder(responder_);
        }
    }

    ImageCacheGovernor(const ImageCacheGovernor&) = delete;
    ImageCacheGovernor& operator=(const ImageCacheGovernor&) = delete;

    /// Empties the cache as soon as `monitor` reports a warning or worse, without
    /// waiting for a poll: the responder runs on the monitor thread and hands the level
    /// to the main thread. The return to no pressure fires no responder, so the owner
    /// still polls for that. Main thread only.
    void watch(MemoryMonitor& monitor) {
        if (watched_) {
            return;
        }
        watched_ = &monitor;
        std::weak_ptr<int> alive = alive_;
        responder_ = monitor.add_pressure_responder([this, alive](MemoryPressureLevel level) {
            if (level < MemoryPressureLevel::warning) {
                return;
            }
            helix::ui::queue_update("ImageCacheGovernor::on_pressure", [this, alive, level]() {
                if (alive.lock()) {
                    on_pressure(level);
                }
            });
        });
    }

    uint32_t budget() const {
        return budget_;
    }

    /// Applies the cache for `level`; a level that changes nothing touches nothing.
    void on_pressure(MemoryPressureLevel level) {
        const uint32_t bytes = image_cache_bytes_at(budget_, level);
        if (applied_ && *applied_ == bytes) {
            return;
        }
        applied_ = bytes;
        apply_image_cache_bytes(bytes);
    }

  private:
    uint32_t budget_;
    std::optional<uint32_t> applied_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
    MemoryMonitor* watched_ = nullptr;
    MemoryMonitor::PressureResponderId responder_ = 0;
};

} // namespace helix
