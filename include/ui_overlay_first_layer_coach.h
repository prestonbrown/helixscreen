// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "display_awake_hold.h"
#include "first_layer_coach.h"
#include "i_moonraker_api.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>

/**
 * @file ui_overlay_first_layer_coach.h
 * @brief First-Layer Coach: the Z offset tuned by eye and touch on a test print
 *
 * The screen asks how today's first layer looks, prints a row of strips from
 * the highest offset down (helix::coach), and replaces Print Status for that
 * print: a map of the strips with the one printing lit, what the next strip
 * changes, two small nudges beside the offset, and two back-off controls that
 * act at once. When the print ends it
 * walks the strips one at a time beside drawings of too high, right and too
 * low; the user picks the best, and the result offers a refining pass and the
 * save every Z-offset surface uses.
 *
 *   SETUP --Start--> STARTING --printing--> RUNNING --print ends--> JUDGE
 *     ^                  |                                            |
 *     '----(failed)------'                         pick ---------> RESULT
 *
 * Leaving the screen while the strips print holds the start height for the
 * rest of the print; leaving the judging without a pick, or discarding,
 * restores the offset the run started from.
 *
 * ## Subject bindings
 *
 * - flc_stage (int) - Stage below
 * - flc_answer (int) - coach::Answer
 * - flc_offset_text / flc_material_text / flc_steps_text / flc_time_line /
 *   flc_time_sub (string): setup
 * - flc_can_start (int), flc_error (string)
 * - flc_strip_count (int); flc_strip_state_N (int, StripLook), flc_strip_offset_N
 *   (string) for N below kMaxStrips: the strip map
 * - flc_now_offset / flc_strip_text / flc_next_text (string), flc_coarse (int),
 *   flc_held, flc_unconfirmed, flc_can_raise, flc_can_lower (int): the printing
 *   screen
 * - flc_judge_title / flc_judge_offset / flc_judge_note (string), flc_judge_candidate,
 *   flc_judge_first, flc_judge_last (int): the judging walk
 * - flc_result_offset / flc_before_offset / flc_result_note / flc_refine_text /
 *   flc_save_note (string), flc_can_refine / flc_can_save (int): the result
 */
namespace helix {
enum class PrintJobState;
}

namespace helix::ui {

class FirstLayerCoachOverlay : public OverlayBase {
  public:
    static constexpr int kMaxStrips = helix::coach::kStripCount;

    enum Stage : int {
        SETUP = 0,
        STARTING = 1,
        RUNNING = 2,
        JUDGE = 3,
        RESULT = 4,
    };

    /// How a strip on the map looks; the values are the XML's ref_values.
    enum StripLook : int {
        Planned = 0,
        Printing = 1,
        Printed = 2,
        BackedOff = 3,
        Judged = 4, ///< the strip the judging walk is on
        Held = 5,   ///< printed after a back-off, at the height the descent stopped at
    };

    FirstLayerCoachOverlay();
    ~FirstLayerCoachOverlay() override;

    void init_subjects() override;
    void deinit_subjects();
    void register_callbacks() override;

    const char* get_name() const override {
        return "First-Layer Coach";
    }
    const char* xml_component() const override {
        return "first_layer_coach_overlay";
    }
    /// Kept: a running test re-raises the coach over Print Status, and the
    /// run's widgets must survive the pop that takes it out of the stack.
    bool destroy_on_close() const override {
        return false;
    }

    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void cleanup() override;

    void set_api(IMoonrakerAPI* api) {
        api_ = api;
    }

    Stage stage() const {
        return stage_;
    }
    /// A test print is running or its strips wait to be judged.
    bool session_active() const;

    /// The setup's plain refusal for @p r, or empty for None.
    static std::string refusal_text(helix::coach::Refusal r);
    /// The judging's line for one strip: why it cannot be picked, or empty.
    static std::string judge_note(const helix::coach::Session::StripResult& strip, bool lowest);

    //
    // Test seams
    //
    helix::coach::Session& session_for_test() {
        return session_;
    }
    /// A run of @p pass from @p start_microns, as if the upload had succeeded
    /// and the print was requested.
    void start_run_for_test(const helix::coach::Pass& pass, int start_microns) {
        run_pass_ = pass;
        session_.start(pass, start_microns, {}, run_layer_mm_);
        saw_printing_ = false;
        set_stage(STARTING);
        begin_observing();
    }
    void on_gcode_line_for_test(const std::string& line) {
        on_gcode_line(line);
    }
    void back_off_for_test(bool to_start) {
        back_off(to_start);
    }
    void nudge_for_test(int direction) {
        nudge(direction);
    }
    void judge_step_for_test(int direction) {
        judge_step(direction);
    }
    /// A tap on the map's row for 0-based @p strip.
    void judge_strip_for_test(int strip) {
        judge_strip(strip);
    }
    int judged_for_test() const {
        return judged_;
    }
    void pick_for_test() {
        pick();
    }
    void left_for_test() {
        on_left();
    }
    void set_raise_on_start_for_test(bool raise) {
        raise_on_start_ = raise;
    }
    void refresh_setup_for_test() {
        refresh_setup();
    }
    /// The confirmation check the running screen's timer makes, at @p now_ms.
    void check_confirmation_for_test(uint32_t now_ms) {
        check_confirmation(now_ms);
    }
    [[nodiscard]] std::string error_for_test() {
        return lv_subject_get_string(&error_);
    }

  private:
    // setup
    void select_answer(int answer);
    void refresh_setup();
    /// Why a run cannot start now, from the printer's state.
    helix::coach::Refusal current_refusal() const;
    helix::coach::PrintParams build_params() const;
    helix::coach::OffsetLimits current_limits(const helix::coach::PrintParams& p) const;
    /// The pass the next Start prints at @p start microns, held inside the
    /// printer's limits; unclamped while the offset is unknown.
    helix::coach::Pass pass_to_print(const helix::coach::PrintParams& p,
                                     std::optional<int> start) const;
    void confirm_and_start();
    void begin_upload();
    /// Uploads the finished test file (strips from @p start microns) and starts it.
    void upload_test_file(const std::string& gcode, int start);
    void start_uploaded_print();
    void fail_start(const std::string& message);
    void delete_test_file();

    // run
    void begin_observing();
    void stop_observing();
    void on_print_state(PrintJobState state);
    void on_gcode_line(const std::string& line);
    void on_offset_reported(int microns);
    void back_off(bool to_start);
    void end_test();
    /// +1 raises the nozzle one hand step, -1 lowers it.
    void nudge(int direction);
    /// Take the test's Print Status page off the stack once the print is over.
    void leave_print_status();
    /// The coach left the stack by the user's hand, not to be raised again.
    void on_left();
    void send_adjustment(const helix::coach::Session::Adjustment& a);
    /// Leave unsaved what was unsaved before the run, plus what the pick changed.
    void settle_adjustment();
    /// Why an offset for the head that printed the strips must not go out now that
    /// the test print is over, or nullptr.
    const char* blocked_after_print() const;
    /// Warn once the printer has reported an offset other than the one the run
    /// asked for for longer than kUnconfirmedMs.
    void check_confirmation(uint32_t now_ms);
    void start_confirm_timer();
    void cancel_confirm_timer();
    static constexpr uint32_t kUnconfirmedMs = 3000;
    static constexpr uint32_t kConfirmCheckMs = 500;
    void refresh_running();
    void refresh_map();

    // judging / result
    void open_judging();
    void judge_step(int direction);
    /// Move the judging to 0-based @p strip, as a tap on the map does.
    void judge_strip(int strip);
    void refresh_judging();
    void pick();
    void show_result();
    void refine();
    void save();
    void discard();
    void close_session();

    void set_stage(Stage s);

    IMoonrakerAPI* api_ = nullptr;
    Stage stage_ = SETUP;
    /// Counts test-file builds, so a thumbnail finishing for an older one uploads nothing.
    unsigned upload_run_ = 0;
    helix::coach::Session session_;
    helix::coach::Answer answer_ = helix::coach::Answer::AboutRight;
    /// The pass the next Start prints: the answer's, or a refinement's.
    std::optional<helix::coach::Pass> next_pass_;
    /// The clamped pass the run prints, and the offset it is relative to.
    helix::coach::Pass run_pass_;
    /// The run's strip height, which bounds how far its passes reach down.
    float run_layer_mm_ = 0.2f;
    std::optional<helix::coach::Refinement> refinement_;
    /// The offset and the unsaved adjustment when the print was requested.
    int offset_before_ = 0;
    int pending_before_ = 0;
    int run_tool_ = -1; ///< the head that printed the strips, -1 when unknown
    int judged_ = 0;
    /// What the printer last reported, which the running screen shows.
    std::optional<int> reported_microns_;
    /// Since when the report has disagreed with what the run asked.
    std::optional<uint32_t> mismatch_since_ms_;
    lv_timer_t* confirm_timer_ = nullptr;
    bool saw_printing_ = false;
    /// The start confirmation is open.
    bool asking_ = false;
    bool raise_on_start_ = true;
    std::string gcode_handler_;

    SubjectManager subjects_;

    helix::Subject stage_subject_{};
    helix::Subject answer_subject_{};
    helix::Subject offset_text_{};
    char offset_text_buf_[64] = {};
    helix::Subject material_text_{};
    char material_text_buf_[64] = {};
    helix::Subject steps_text_{};
    char steps_text_buf_[64] = {};
    helix::Subject time_line_{};
    char time_line_buf_[128] = {};
    helix::Subject time_sub_{};
    char time_sub_buf_[192] = {};
    helix::Subject can_start_{};
    helix::Subject error_{};
    char error_buf_[512] = {};

    helix::Subject strip_count_{};
    helix::Subject strip_state_[kMaxStrips]{};
    helix::Subject strip_offset_[kMaxStrips]{};
    char strip_offset_buf_[kMaxStrips][48] = {};
    helix::Subject now_offset_{};
    char now_offset_buf_[24] = {};
    helix::Subject strip_text_{};
    char strip_text_buf_[48] = {};
    helix::Subject next_text_{};
    char next_text_buf_[128] = {};
    helix::Subject coarse_{};
    helix::Subject held_{};
    helix::Subject unconfirmed_{};
    helix::Subject can_raise_{};
    helix::Subject can_lower_{};

    helix::Subject judge_title_{};
    char judge_title_buf_[48] = {};
    helix::Subject judge_offset_{};
    char judge_offset_buf_[24] = {};
    helix::Subject judge_note_{};
    char judge_note_buf_[256] = {};
    helix::Subject judge_candidate_{};
    helix::Subject judge_first_{};
    helix::Subject judge_last_{};

    helix::Subject result_offset_{};
    char result_offset_buf_[24] = {};
    helix::Subject before_offset_{};
    char before_offset_buf_[24] = {};
    helix::Subject result_note_{};
    char result_note_buf_[320] = {};
    helix::Subject refine_text_{};
    char refine_text_buf_[48] = {};
    helix::Subject save_note_{};
    char save_note_buf_[160] = {};
    helix::Subject can_refine_{};
    helix::Subject can_save_{};

    /// Held while the judging or the result waits on the user.
    helix::DisplayAwakeToken decision_awake_;

    ObserverGuard print_state_observer_;
    ObserverGuard offset_observer_;
    /// The save waits for the test print to let go of the machine.
    ObserverGuard save_wait_observer_;
    /// A start whose answer was lost (print_start_watch.h).
    ObserverGuard start_observer_;
};

inline FirstLayerCoachOverlay& get_global_first_layer_coach_overlay() {
    return lazy_global<FirstLayerCoachOverlay>("FirstLayerCoachOverlay");
}

} // namespace helix::ui
