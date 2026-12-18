// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_statistics_overlay.h
 * @brief The filament system's Statistics screen, from AMS device operations
 *
 * Shows what the backend's IAmsStatistics keeps: service counters with a Reset
 * each, lifetime totals, the average swap time per phase and each lane's loading
 * health. A group the system keeps nothing for is hidden.
 *
 * @threading Main thread only
 */

#pragma once

#include "ams_statistics.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <lvgl/lvgl.h>

#include <string>
#include <vector>

namespace helix::ui {

class AmsStatisticsOverlay : public OverlayBase {
  public:
    ~AmsStatisticsOverlay() override;

    void init_subjects() override;
    void register_callbacks() override;

    const char* get_name() const override {
        return "Statistics";
    }
    const char* xml_component() const override {
        return "ams_statistics_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    lv_obj_t* create(lv_obj_t* parent) override;
    void on_activate() override;

    /// Rebuilds the rows from the backend's statistics when what they show changed.
    void refresh();

  protected:
    void before_show() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_ui_destroyed() override;

  private:
    void rebuild(const AmsStatistics& stats);
    void confirm_reset(size_t index);

    /// The counters the rows show, by row index.
    std::vector<MaintenanceCounter> shown_counters_;
    /// Every text the rows show, to skip a rebuild that would change nothing.
    std::vector<std::string> shown_text_;

    ObserverGuard data_observer_;
    helix::Subject has_counters_{};
    helix::Subject has_totals_{};
    helix::Subject has_swap_times_{};
    helix::Subject has_lanes_{};
    SubjectManager subjects_;
};

inline AmsStatisticsOverlay& get_ams_statistics_overlay() {
    return lazy_global<AmsStatisticsOverlay>("AmsStatisticsOverlay");
}

} // namespace helix::ui
