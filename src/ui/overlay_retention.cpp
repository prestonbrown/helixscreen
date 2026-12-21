// SPDX-License-Identifier: GPL-3.0-or-later

#include "overlay_retention.h"

#include "ui_nav_backdrop.h"

#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "overlay_base.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <lvgl.h>

namespace helix::ui {

namespace {

/// Share of total RAM closed overlays may hold, and its ceiling. A 512 MB
/// printer gets ~7.7 MB, the common overlays' measured footprint with room to
/// spare; a 4 GB Pi stops at the ceiling.
constexpr std::size_t kRetainedRamShareDivisor = 64;
constexpr std::size_t kRetainedBytesCeiling = 16u * 1024 * 1024;
/// More trees than a user moves between in a session's routine.
constexpr std::size_t kRetainedTreesMax = 12;

OverlayRetentionBudget system_budget() {
    return overlay_retention_budget(get_system_memory_info(),
                                    MemoryMonitor::instance().pressure_level());
}

} // namespace

bool overlay_retention_possible(const MemoryInfo& mem) {
    return kRetainClosedOverlays && mem.is_good_device();
}

OverlayRetentionBudget overlay_retention_budget(const MemoryInfo& mem, MemoryPressureLevel level) {
    if (!overlay_retention_possible(mem) || mem.is_low_memory() ||
        level >= MemoryPressureLevel::warning) {
        return {};
    }
    OverlayRetentionBudget budget;
    budget.max_bytes = std::min(mem.total_kb * std::size_t{1024} / kRetainedRamShareDivisor,
                                kRetainedBytesCeiling);
    budget.max_trees = kRetainedTreesMax;
    return budget;
}

std::size_t count_tree_objects(lv_obj_t* root) {
    if (!root) {
        return 0;
    }
    std::size_t count = 1;
    const uint32_t children = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < children; ++i) {
        count += count_tree_objects(lv_obj_get_child(root, static_cast<int32_t>(i)));
    }
    return count;
}

RetainedTreeLru::Admission RetainedTreeLru::admit(const void* key, std::size_t bytes,
                                                  const OverlayRetentionBudget& budget) {
    Admission result;
    remove(key);
    if (!budget.allows_any() || bytes > budget.max_bytes) {
        return result;
    }
    while (!entries_.empty() &&
           (entries_.size() + 1 > budget.max_trees || bytes_ + bytes > budget.max_bytes)) {
        result.evicted.push_back(entries_.back().first);
        bytes_ -= entries_.back().second;
        entries_.pop_back();
    }
    entries_.emplace_front(key, bytes);
    bytes_ += bytes;
    result.admitted = true;
    return result;
}

bool RetainedTreeLru::remove(const void* key) {
    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [key](const auto& entry) { return entry.first == key; });
    if (it == entries_.end()) {
        return false;
    }
    bytes_ -= it->second;
    entries_.erase(it);
    return true;
}

std::vector<const void*> RetainedTreeLru::take_all() {
    std::vector<const void*> keys;
    keys.reserve(entries_.size());
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        keys.push_back(it->first);
    }
    entries_.clear();
    bytes_ = 0;
    return keys;
}

bool RetainedTreeLru::contains(const void* key) const {
    return std::any_of(entries_.begin(), entries_.end(),
                       [key](const auto& entry) { return entry.first == key; });
}

OverlayRetention& OverlayRetention::instance() {
    // Never freed: overlays forget themselves here from static destructors.
    static auto* retention = new OverlayRetention();
    return *retention;
}

void OverlayRetention::enable() {
    if (enabled_) {
        return;
    }
    enabled_ = true;
    if (!responder_id_) {
        // The monitor thread calls this; the trees are freed on the UI thread.
        responder_id_ =
            MemoryMonitor::instance().add_pressure_responder([](MemoryPressureLevel level) {
                if (level < MemoryPressureLevel::warning) {
                    return;
                }
                helix::ui::queue_update("OverlayRetention::pressure", [] {
                    OverlayRetention::instance().release_all("memory pressure");
                });
            });
    }
    // Shared styles follow a theme change in place; colors a build set by hand
    // (canvases, charts, local styles) keep the old palette. The subject also
    // fires on subscription and on a re-apply of the same palette.
    lv_subject_t* theme = theme_manager_get_changed_subject();
    if (helix::subject_is_live(theme)) {
        palette_key_ = active_palette_key();
        theme_observer_ = observe<int>(
            theme, this,
            [](OverlayRetention* self, int) {
                std::string key = active_palette_key();
                if (key == self->palette_key_) {
                    return;
                }
                self->palette_key_ = std::move(key);
                self->release_all("theme change");
            },
            subject_never_freed());
    }
}

void OverlayRetention::disable() {
    if (responder_id_) {
        MemoryMonitor::instance().remove_pressure_responder(responder_id_);
        responder_id_ = 0;
    }
    theme_observer_.reset();
    release_all("retention off");
    enabled_ = false;
}

void OverlayRetention::set_budget_source(BudgetSource source) {
    budget_source_ = source;
}

OverlayRetentionBudget OverlayRetention::current_budget() const {
    if (!enabled_) {
        return {};
    }
    return budget_source_ ? budget_source_() : system_budget();
}

bool OverlayRetention::may_ever_retain() const {
    if (!enabled_) {
        return false;
    }
    return budget_source_ || overlay_retention_possible(get_system_memory_info());
}

bool OverlayRetention::retain_closed(OverlayBase& overlay) {
    lv_obj_t* root = overlay.get_root();
    if (!enabled_ || !root || !overlay.keep_tree_when_closed()) {
        return false;
    }
    // Hand-painted colors in a tree built before a palette change stay old; a
    // tree open during the change is not seen by the observer's release.
    if (overlay.built_palette() != active_palette_key()) {
        spdlog::debug("[OverlayRetention] frees {} (palette changed while open)",
                      overlay.get_name());
        return false;
    }
    const std::size_t objects = count_tree_objects(root);
    const std::size_t bytes = estimate_tree_bytes(objects);
    auto admission = lru_.admit(&overlay, bytes, current_budget());
    for (const void* key : admission.evicted) {
        release(key, "making room");
    }
    spdlog::debug("[OverlayRetention] {} {} ({} objects, ~{} KB); {} kept, ~{} KB",
                  admission.admitted ? "keeps" : "frees", overlay.get_name(), objects, bytes / 1024,
                  lru_.size(), lru_.bytes() / 1024);
    return admission.admitted;
}

void OverlayRetention::forget(const OverlayBase* overlay) {
    lru_.remove(overlay);
}

bool OverlayRetention::is_retained(const OverlayBase* overlay) const {
    return lru_.contains(overlay);
}

void OverlayRetention::release(const void* key, const char* why) {
    // Keys are only ever OverlayBase pointers retain_closed() admitted, and an
    // overlay forgets itself before it is destroyed.
    auto* overlay = const_cast<OverlayBase*>(static_cast<const OverlayBase*>(key));
    spdlog::debug("[OverlayRetention] releases {} ({})", overlay->get_name(), why);
    overlay->release_kept_tree();
}

std::size_t OverlayRetention::release_all(const char* why) {
    const auto keys = lru_.take_all();
    if (!keys.empty()) {
        spdlog::info("[OverlayRetention] releasing {} kept overlay trees ({})", keys.size(), why);
    }
    for (const void* key : keys) {
        release(key, why);
    }
    return keys.size();
}

} // namespace helix::ui
