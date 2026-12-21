// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_buffer_slider.h"
#include "ui_modal.h"

#include "ams_types.h"
#include "buffer_reading.h"
#include "core/observer_guard.h"
#include "core/subject.h"

#include <memory>

namespace helix::ui {
class UiClogBar;
} // namespace helix::ui

/**
 * @brief Read-only modal for one filament buffer: an upright slider with its
 *        last minute scrolling out to the right, the reading and target, the
 *        lean in words, and the rows the filament system adds of its own
 *        (AmsTypeTraits::buffer_rows: spool motor, gear sync and flow for a
 *        sync drive; buffer state and distance to fault for a unit buffer).
 *        Closed by its X; nothing to confirm.
 *
 * Live while open: every row is re-read from the backend on each AmsState data
 * revision or backend-count change.
 *
 * Subjects are static (shared across instances): the XML engine has one name
 * scope, and a successor can open before the previous instance is freed.
 * StaticSubjectRegistry releases them at exit.
 */
class BufferStatusModal : public Modal {
  public:
    BufferStatusModal();
    ~BufferStatusModal() override;

    const char* get_name() const override {
        return "Buffer Status";
    }
    const char* component_name() const override {
        return "buffer_status_modal";
    }

    /// Convenience: create the modal for one unit's buffer and show it; -1 is
    /// the buffer feeding the toolhead. One-shot and stack-owned - ModalStack
    /// frees the instance when its entry goes (#1382).
    static void show_for(int effective_unit);

  protected:
    void on_show() override;

  private:
    friend class TestableBufferStatusModal;
    friend class BufferStatusModalProbe;

    static void init_subjects();
    static void on_flow_info_clicked(lv_event_t* e);
    /// Write the modal's subjects for one unit's buffer, and return the
    /// reading the slider draws.
    helix::BufferReading populate(const helix::AmsSystemInfo& info, int effective_unit);
    /// populate() from the active backend's current snapshot, and put the
    /// slider on the same reading.
    void refresh();

    std::unique_ptr<helix::ui::UiBufferSlider> slider_;
    /// The clog reading above the columns. Owned here so it is torn down
    /// before Modal::~Modal() frees the dialog tree it points into.
    std::unique_ptr<helix::ui::UiClogBar> clog_bar_;

    // Static subjects + backing buffers (persist across modal instances)
    static helix::Subject type_subject_;
    static helix::Subject show_meter_subject_;
    static helix::Subject show_espooler_subject_;
    static helix::Subject show_flow_subject_;
    static helix::Subject show_distance_subject_;

    static helix::Subject description_subject_;
    static char description_buf_[128];
    static helix::Subject show_reading_subject_;
    static helix::Subject status_subject_; ///< ClogMeterStatus of the reading, for its colour
    static helix::Subject value_subject_;
    static char value_buf_[64];
    static helix::Subject target_subject_;
    static char target_buf_[48];
    static helix::Subject trace_caption_subject_;
    static char trace_caption_buf_[64];
    /// Shown when the filament system reports no buffer/flow data at all, so
    /// the dialog says why instead of rendering an empty box.
    static helix::Subject unsupported_subject_;
    static char unsupported_buf_[128];
    static helix::Subject espooler_value_subject_;
    static char espooler_buf_[128];
    static helix::Subject gear_sync_value_subject_;
    static char gear_sync_buf_[32];
    static helix::Subject flow_value_subject_;
    static char flow_buf_[32];
    /// The sync-feedback flow row's (i): offered, and whether its explanation
    /// stands in place of the trace.
    static helix::Subject flow_help_available_subject_;
    static helix::Subject flow_help_open_subject_;
    static helix::Subject show_feedback_subject_;
    static helix::Subject feedback_value_subject_;
    static char feedback_buf_[32];
    static helix::Subject state_subject_;
    static char state_buf_[128];
    static helix::Subject fault_distance_subject_;
    static char fault_distance_buf_[128];

    int effective_unit_ = 0;
    ObserverGuard revision_observer_;
    ObserverGuard backend_observer_;
};
