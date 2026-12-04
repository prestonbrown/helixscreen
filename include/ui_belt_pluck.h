// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_frequency_response_chart.h"
#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "belt_pluck_run.h"
#include "core/subject.h"
#include "subject_managed_panel.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace helix::calibration {
class IAccelBatchSource;
}

namespace helix::ui {

/**
 * @brief Belt Tension's pluck mode: the stream, the run, and the bp_* subjects
 *
 * belt_pluck_view.xml draws what this publishes. The source's batches are read on
 * its own thread (a pluck read is tens of milliseconds on a CB1); only the run's
 * snapshot crosses to the LVGL thread, through a lifetime-token defer, so a panel
 * that left never hears a late batch. stop() joins the source on every exit path.
 */
class BeltPluckController {
  public:
    /// @param cpu_clock_ns times the pluck reads; the reading thread's CPU time
    ///        (read_thread_cpu_ns) unless a test hands in its own.
    explicit BeltPluckController(std::function<uint64_t()> cpu_clock_ns = {});
    ~BeltPluckController();
    BeltPluckController(const BeltPluckController&) = delete;
    BeltPluckController& operator=(const BeltPluckController&) = delete;

    void init_subjects();
    void deinit_subjects();

    /// Find the chart host and the gap gauge in a freshly built view.
    void attach(lv_obj_t* view_root);
    /// The view's tree is going away: drop every pointer into it.
    void detach();

    /// Start listening: a fresh run, from the quiet recording. @p source defaults to
    /// make_pluck_batch_source(); a test hands in its own.
    bool start(const std::string& socket_path, const std::string& accel_chip,
               std::unique_ptr<helix::calibration::IAccelBatchSource> source = nullptr);
    /// Stop the stream (joins its thread) and forget the run.
    void stop();
    /// bp_preparing: the head is homing and settling before listening, LVGL thread.
    void set_preparing(bool on);

    [[nodiscard]] bool listening() const {
        return source_ != nullptr;
    }

    /// The longest one pluck read may take on this board (pluck_read_budget_ms).
    void set_read_budget_ms(double budget_ms) {
        read_budget_ms_.store(budget_ms);
    }
    /// Reports a read time measured on this board, on the LVGL thread: once per
    /// session from the fastest of kProbeReads timed reads at its start, and again
    /// with too_slow when live reads fall behind (more than kSlowReadsAllowed over the
    /// budget in a row), which also stops the session.
    void set_on_measured(std::function<void(double read_ms, bool too_slow)> on_measured) {
        on_measured_ = std::move(on_measured);
    }
    /// Probe reads at a session's start; the fastest counts, so one spike cannot.
    static constexpr int kProbeReads = 3;
    /// Live reads over the budget in a row that are let pass; one more ends the session.
    static constexpr int kSlowReadsAllowed = 1;

    /// Where a stream that fails is reported, on the LVGL thread.
    void set_on_error(std::function<void(const std::string&)> on_error) {
        on_error_ = std::move(on_error);
    }

    /// Called on the LVGL thread each time a run reaches its comparison of the two
    /// belts: once per Compare, again after a belt is plucked over and compared anew.
    void
    set_on_compared(std::function<void(const helix::calibration::PluckComparison&)> on_compared) {
        on_compared_ = std::move(on_compared);
    }

    void skip_taps();
    void next();
    void restart_belt();
    void repluck(helix::calibration::PluckBelt belt);

  private:
    void on_batch_bg(const helix::calibration::AccelBatch& batch);
    /// Snapshots carry the order they were taken in: a deferred one that a button's
    /// newer one already overtook is dropped.
    void publish(const helix::calibration::PluckRunSnapshot& snap, uint64_t seq);
    void publish_chart(const helix::calibration::PluckRunSnapshot& snap);
    void act(const std::function<void(helix::calibration::BeltPluckRun&)>& action);

    std::unique_ptr<helix::calibration::IAccelBatchSource> source_;
    /// The run, touched on the source's thread and by the buttons on the LVGL thread.
    std::mutex run_mutex_;
    std::unique_ptr<helix::calibration::BeltPluckRun> run_;
    void report_measured(double read_ms, bool too_slow);

    std::function<uint64_t()> cpu_clock_ns_;
    /// Set on the LVGL thread, read on the source's thread.
    std::atomic<double> read_budget_ms_{250.0};
    /// The source's thread only.
    bool probed_ = false;
    int slow_in_a_row_ = 0;
    bool too_slow_ = false;
    std::function<void(double, bool)> on_measured_;
    uint64_t next_seq_ = 0;      ///< under run_mutex_
    uint64_t published_seq_ = 0; ///< LVGL thread only
    std::function<void(const std::string&)> on_error_;
    std::function<void(const helix::calibration::PluckComparison&)> on_compared_;
    /// The last published snapshot carried a comparison; LVGL thread only.
    bool compared_ = false;
    helix::AsyncLifetimeGuard lifetime_;

    helix::ui::WidgetRef chart_host_;
    helix::ui::WidgetRef gauge_;
    ui_frequency_response_chart_t* chart_ = nullptr;
    int chart_series_ = -1;

  public:
    /// Text buffers hold the longest translation (UTF-8 bytes): Russian runs about twice
    /// the English, Japanese three bytes a character.
    static constexpr size_t kLongTextBytes = 320; ///< the advice and the hum warning
    static constexpr size_t kNoteTextBytes = 192; ///< a reading's note, the hint, the status
    static constexpr size_t kShortTextBytes = 64; ///< the belt title, the button, the gap

  private:
    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject phase_subject_{};
    helix::Subject preparing_subject_{};
    helix::Subject heard_subject_{};
    helix::Subject quiet_pct_subject_{};
    helix::Subject taps_subject_{};
    helix::Subject has_hum_subject_{};
    helix::Subject hum_subject_{};
    char hum_buf_[kLongTextBytes] = {};
    helix::Subject belt_title_subject_{};
    char belt_title_buf_[kShortTextBytes] = {};
    helix::Subject reading_subject_{};
    char reading_buf_[32] = {};
    helix::Subject reading_note_subject_{};
    char reading_note_buf_[kNoteTextBytes] = {};
    std::array<helix::Subject, helix::calibration::kPluckChipsShown> chip_text_subjects_{};
    std::array<std::array<char, 16>, helix::calibration::kPluckChipsShown> chip_text_bufs_{};
    std::array<helix::Subject, helix::calibration::kPluckChipsShown> chip_kind_subjects_{};
    helix::Subject listen_hint_subject_{};
    char listen_hint_buf_[kNoteTextBytes] = {};
    helix::Subject listen_status_subject_{};
    char listen_status_buf_[kNoteTextBytes] = {};
    helix::Subject next_text_subject_{};
    char next_text_buf_[kShortTextBytes] = {};
    helix::Subject can_next_subject_{};
    helix::Subject a_hz_subject_{};
    char a_hz_buf_[24] = {};
    helix::Subject b_hz_subject_{};
    char b_hz_buf_[24] = {};
    helix::Subject gap_subject_{};
    char gap_buf_[kShortTextBytes] = {};
    helix::Subject verdict_subject_{};
    helix::Subject advice_subject_{};
    char advice_buf_[kLongTextBytes] = {};
};

/// What a chip's text and kind subject show for one pluck (pure; kind 0 hides it).
struct PluckChipView {
    std::string text;
    int kind = 0;
};
PluckChipView pluck_chip_view(const helix::calibration::PluckChip& chip);

/// A belt's title while it is plucked: "BELT A", and the name "Which belt is which?" gave
/// it once the belts are named. Pluck belt A is Sweep's Path A: both turn stepper_y.
std::string pluck_belt_title(helix::calibration::PluckBelt belt,
                             helix::calibration::BeltLayout layout);

/// Compare's advice line, in the current language.
std::string pluck_advice(const helix::calibration::PluckComparison& comparison);

} // namespace helix::ui
