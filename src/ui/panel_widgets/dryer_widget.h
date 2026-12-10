// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "dryer_summary.h"
#include "panel_widget.h"
#include "src/ui/panel_widgets/dryer_layout.h"

#include <array>
#include <functional>

namespace helix {

/// Home widget for filament drying. dryer_model summarises the three drying sources;
/// this widget measures what each rung would draw, decides the rung with
/// decide_dryer_layout() and publishes the verdict and the texts as this copy's subjects,
/// which panel_widget_dryer.xml binds as `${inst}_<name>`. A tap opens the environment overlay, or
/// the chamber or bed modal when no box has a dryer; at Full a tap on a row opens that row's
/// source. The tile never starts or stops a cycle.
class DryerWidget : public PanelWidget {
  public:
    explicit DryerWidget(const std::string& instance_id);
    ~DryerWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    bool fits_at(int width_px, int height_px) const override;

    static void clicked_cb(lv_event_t* e);

  private:
    /// The most source rows Full lists.
    static constexpr int kMaxRows = 8;

    struct SummaryState;
    static SummaryState read_state();
    DryerVerdict decide(int width_px, int height_px, const SummaryState& state) const;
    void publish_verdict();
    void publish_texts();
    void on_summary_changed();

    /// This copy's subjects, owned by instance_subjects().
    struct Row {
        lv_subject_t* name;
        lv_subject_t* time;
        lv_subject_t* detail;
        lv_subject_t* pct;
    };
    struct Subjects {
        lv_subject_t* rung;
        lv_subject_t* show_icon;
        lv_subject_t* show_drop;
        lv_subject_t* drop_rung;
        lv_subject_t* show_ring;
        lv_subject_t* ring_pct;
        lv_subject_t* show_info;
        lv_subject_t* show_time;
        lv_subject_t* show_name;
        lv_subject_t* show_temp;
        lv_subject_t* show_rh_detail;
        lv_subject_t* show_rh;
        lv_subject_t* show_status;
        lv_subject_t* show_end;
        lv_subject_t* show_count;
        lv_subject_t* show_times;
        lv_subject_t* row_count;
        lv_subject_t* time_text;
        lv_subject_t* name_text;
        lv_subject_t* temp_text;
        lv_subject_t* rh_detail_text;
        lv_subject_t* rh_text;
        lv_subject_t* status_text;
        lv_subject_t* end_text;
        lv_subject_t* count_text;
        lv_subject_t* times_text;
        std::array<Row, kMaxRows> rows;
    };
    Subjects subj_;
    /// Full composed rows that a smaller rung has not cleared yet.
    bool rows_composed_ = false;

    DryerVerdict verdict_;
    /// The state the verdict was decided for; a change re-decides, because the content
    /// being measured changed.
    bool decided_drying_ = false;
    bool decided_multi_ = false;
    bool decided_progress_known_ = false;
    int decided_sources_ = 0;

    ObserverGuard version_observer_;
    ObserverGuard language_observer_;
    ObserverGuard temp_unit_observer_;

    // Declared last so it is torn down first, expiring every token the observer
    // captured before it is destroyed.
    helix::AsyncLifetimeGuard lifetime_;
};

void register_dryer_widget();

/// Replaces what a tap opens, so a test can see which source a tap routed to. Pass an empty
/// function to restore the real overlays and modals.
void set_dryer_open_hook_for_test(std::function<void(const DryerTap&)> hook);

} // namespace helix
