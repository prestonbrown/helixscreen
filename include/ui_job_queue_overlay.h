// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "overlay_base.h"

#include <string>

class JobQueueOverlayTestAccess;

namespace helix {

/**
 * @brief Slide-in panel showing the job queue with management actions
 *
 * Displays queued print jobs with delete capability, and provides the queue
 * start/pause toggle in its header. Populated dynamically from JobQueueState.
 * Opened from the home tile, the print status "Up next" line and the printer
 * manager chip.
 */
class JobQueueOverlay : public OverlayBase {
    friend class ::JobQueueOverlayTestAccess;

  public:
    JobQueueOverlay();
    ~JobQueueOverlay() override;

    const char* get_name() const override {
        return "Job Queue";
    }
    const char* xml_component() const override {
        return "job_queue_overlay";
    }
    /// The list is rebuilt for each open.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;
    HELIX_KIND_TAG(JobQueueOverlay)

    /// Open the panel, refreshing the job list from the printer's queue.
    bool open(lv_obj_t* parent);

    /// Registers the XML event callbacks job_queue_row and the panel use. The home
    /// Job Queue widget builds rows before any panel opens, so it calls this too.
    static void register_row_callbacks();

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    void on_activate() override;
    void on_dismissed() override;
    void on_ui_destroyed() override;

  private:
    static bool row_callbacks_registered_;

    void populate_job_list();
    /// Hangs a job's id and filename on a job_queue_row for its callbacks.
    static void attach_row_data(lv_obj_t* row, const std::string& job_id,
                                const std::string& filename);
    void toggle_queue();
    void remove_job(const std::string& job_id);
    void start_job(const std::string& job_id, const std::string& filename);

    // Observer for auto-refresh when queue data changes
    ObserverGuard count_observer_;
    bool list_rebuild_pending_ = false; ///< Coalesces rapid count observer notifications
};

/// The one queue panel every opener shares.
inline JobQueueOverlay& get_job_queue_overlay() {
    return lazy_global<JobQueueOverlay>("JobQueueOverlay");
}

} // namespace helix
