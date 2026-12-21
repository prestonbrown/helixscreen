// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "memory_monitor.h"
#include "memory_utils.h"

#include <cstdint>
#include <optional>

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

/// Sets LVGL's decoded-image cache to `bytes`. Shrinking it frees what no longer fits
/// at once, so the memory comes back when pressure asks for it, not at the next
/// insert. Main thread only.
void apply_image_cache_bytes(uint32_t bytes);

/// The size LVGL's decoded-image cache holds right now: 0 while it is off or emptied
/// under memory pressure.
uint32_t image_cache_max_bytes();

/// Keeps LVGL's decoded-image cache at its budget, emptied while memory is under
/// pressure. Main thread only.
class ImageCacheGovernor {
  public:
    explicit ImageCacheGovernor(uint32_t budget) : budget_(budget) {}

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
};

} // namespace helix
