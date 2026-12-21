// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "memory_monitor.h"
#include "memory_utils.h"
#include "overlay_base.h"

#include <cstddef>
#include <cstdint>
#include <list>
#include <string>
#include <utility>
#include <vector>

namespace helix::ui {

/// Whether a closed overlay may keep its widget tree at all. Off on the ESP32,
/// whose UI heap is budgeted apart and holds one overlay at a time.
#if defined(HELIX_PLATFORM_ESP32)
inline constexpr bool kRetainClosedOverlays = false;
#else
inline constexpr bool kRetainClosedOverlays = true;
#endif

/// Heap one built widget costs, averaged over whole overlay trees: the object,
/// its styles, labels' text and the XML engine's per-instance bindings.
/// Measured on the 64-bit desktop mock at 800x480 (heap delta of create()
/// over the tree's object count, 10 common overlays): 690-940 bytes, 2.2 KB
/// for Motion's jog pad, 970 over all of them. 32-bit boards cost less.
inline constexpr std::size_t kRetainedBytesPerObject = 1024;

/// How much closed overlay UI may stay built.
struct OverlayRetentionBudget {
    std::size_t max_bytes = 0;
    std::size_t max_trees = 0;

    bool allows_any() const {
        return max_bytes > 0 && max_trees > 0;
    }
};

/// Whether a board with @p mem can keep a closed tree at any pressure: never on
/// the ESP32 or below the good RAM tier.
bool overlay_retention_possible(const MemoryInfo& mem);

/// The budget for the memory the system has now: none below the good RAM
/// tier, while available memory is low, or under warning pressure or worse;
/// otherwise a share of total RAM.
OverlayRetentionBudget overlay_retention_budget(const MemoryInfo& mem, MemoryPressureLevel level);

/// Estimated heap of a tree of @p object_count widgets.
inline std::size_t estimate_tree_bytes(std::size_t object_count) {
    return object_count * kRetainedBytesPerObject;
}

/// Widgets in the tree under @p root, the root included. 0 for null.
std::size_t count_tree_objects(lv_obj_t* root);

/// Least-recently-closed set of kept trees within a budget. Pure: no LVGL.
class RetainedTreeLru {
  public:
    struct Admission {
        bool admitted = false;
        /// Keys pushed out to make room, oldest first.
        std::vector<const void*> evicted;
    };

    /// Keep @p key (most recent) at @p bytes, evicting the oldest entries until
    /// the set fits @p budget. A tree bigger than the whole budget is refused
    /// and evicts nothing. A key already present is refreshed.
    Admission admit(const void* key, std::size_t bytes, const OverlayRetentionBudget& budget);
    /// Drop @p key; false when it was not kept.
    bool remove(const void* key);
    /// Every kept key, oldest first, leaving the set empty.
    std::vector<const void*> take_all();

    bool contains(const void* key) const;
    std::size_t size() const {
        return entries_.size();
    }
    std::size_t bytes() const {
        return bytes_;
    }

  private:
    /// Front is the most recently closed.
    std::list<std::pair<const void*, std::size_t>> entries_;
    std::size_t bytes_ = 0;
};

/**
 * @brief Which closed overlays keep their widget tree, so reopening skips the build
 *
 * OverlayBase::show()'s close callback asks retain_closed(); a kept tree stays
 * hidden and registered, and the next show() pushes it as it is. Trees leave
 * the set least recently closed first when a newer one needs the room, all at
 * once when MemoryMonitor reports warning pressure, and one by one when
 * their overlay is shown, embedded, destroyed or cleaned up, and all at once
 * on a palette change: colors a build paints by hand would show the old theme.
 * Main thread only.
 *
 * Off until enable(): the app turns it on at startup, so a unit test sees the
 * destroy-on-close behavior unless it opts in.
 */
class OverlayRetention {
  public:
    using BudgetSource = OverlayRetentionBudget (*)();

    static OverlayRetention& instance();

    /// Turn retention on and register the pressure responder and the theme
    /// observer (idempotent).
    void enable();
    /// Turn it off, releasing every kept tree.
    void disable();
    bool enabled() const {
        return enabled_;
    }

    /// Close-time decision for @p overlay, whose tree is built and off the
    /// stack: true when it is kept. Evicts older trees to make room.
    bool retain_closed(OverlayBase& overlay);
    /// The tree is in use again or gone: stop tracking it, freeing nothing.
    void forget(const OverlayBase* overlay);
    bool is_retained(const OverlayBase* overlay) const;
    /// Destroy every kept tree. Returns how many.
    std::size_t release_all(const char* why);

    std::size_t retained_count() const {
        return lru_.size();
    }
    std::size_t retained_bytes() const {
        return lru_.bytes();
    }

    /// The budget retain_closed() and the prewarm read. nullptr restores the
    /// system one (meminfo + MemoryMonitor).
    void set_budget_source(BudgetSource source);
    OverlayRetentionBudget current_budget() const;
    /// False when no budget this session can grant will ever keep a tree.
    bool may_ever_retain() const;

  private:
    OverlayRetention() = default;
    void release(const void* key, const char* why);

    bool enabled_ = false;
    RetainedTreeLru lru_;
    BudgetSource budget_source_ = nullptr;
    MemoryMonitor::PressureResponderId responder_id_ = 0;
    ObserverGuard theme_observer_;
    /// The palette the kept trees were built in.
    std::string palette_key_;
};

} // namespace helix::ui
