// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The screen every firmware calibration routine runs on: its intro, then its
// actions through ScriptedStep, then how it ended. The routine lives here, not
// in the view, so leaving the screen mid-routine leaves it running and
// reopening shows where it is. A routine that stopped for a power cycle is
// picked up from the calibration history once the printer is back.

#include "ui_calibration_holds.h"

#include "calibration_routines.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "scripted_step.h"
#include "subject_managed_panel.h"

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix::ui {

/// What decides whether a routine waiting after a power cycle may open its
/// screen by itself.
struct ResumeGate {
    /// A print owns the machine (printing or paused).
    bool job_holds_machine = false;
    /// A dialog is up.
    bool modal_up = false;
    /// First-run setup or its tour is still under way.
    bool setup_running = false;
    /// The screen already opened by itself once since this app started.
    bool opened_this_session = false;
};

/// True when nothing would be covered or interrupted: no print holds the
/// machine, no dialog is up, setup is done, and it has not opened by itself
/// before in this session. Otherwise the routine's tile says it can go on.
[[nodiscard]] bool resume_opens_itself(const ResumeGate& gate);

/// Sees Klipper restart under a live connection: ready, then not, with the
/// connection up throughout. A dropped connection forgets the ready it saw, so
/// reconnecting to a Klipper still starting is not counted. Main thread.
class KlipperRestartWatch {
  public:
    /// Feed the state; true once on each restart seen. @p reported is false
    /// while Klipper's state is the placeholder a connection starts with.
    bool update(bool connected, bool reported, bool ready) {
        if (!connected) {
            seen_ready_ = false;
            return false;
        }
        if (!reported) {
            return false;
        }
        if (ready) {
            seen_ready_ = true;
            return false;
        }
        const bool restarted = seen_ready_;
        seen_ready_ = false;
        return restarted;
    }

  private:
    bool seen_ready_ = false;
};

/// Whether the printer's host rebooted since Klipper's eventtime was
/// @p then_eventtime: it reads lower now. Unknown (0) on either side is no.
[[nodiscard]] inline bool host_rebooted_since(double then_eventtime, double now_eventtime) {
    return then_eventtime > 0.0 && now_eventtime > 0.0 && now_eventtime < then_eventtime;
}

class CalibrationRoutineOverlay : public OverlayBase, public calibration::RoutineHost {
  public:
    /// The most ways one routine runs that the intro shows.
    static constexpr size_t kMaxVariants = 4;

    const char* get_name() const override {
        return "Calibration routine";
    }
    const char* xml_component() const override {
        return "calibration_routine_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }
    lv_obj_t* create(lv_obj_t* parent) override;
    void init_subjects() override;

    /// Open routine @p step_id of the connected printer at its intro, or at
    /// where it is when it is the one running. False for a routine this
    /// printer does not offer.
    bool open(const std::string& step_id);
    /// Open at "the printer is back" for @p point, whose routine goes on from
    /// its action once the owner taps Continue. False when this printer does
    /// not offer the routine.
    bool open_resume(const calibration::ResumePoint& point);

    void choose_variant(int index);

    /// The resume page opened by itself, or its notice showed, since this app
    /// started (init_calibration_routine_handlers).
    bool resume_opened_this_session_ = false;
    bool resume_noticed_this_session_ = false;
    /// The intro's Start, and the resume page's Continue.
    void start();
    /// Stop, confirming first when stopping restarts the firmware.
    void stop();
    /// The footer's primary: the prompt's button, Continue, or Done.
    void primary();
    /// The header's back.
    void back();

    /// A routine is under way: running, or waiting on the owner or a power cycle.
    [[nodiscard]] bool busy() const {
        return step_ != nullptr;
    }
    /// The resume page is up, waiting for the owner's Continue.
    [[nodiscard]] bool resume_shown() const {
        return mode_ == Mode::Resume;
    }
    /// The running routine waits for the printer to come back from a power cycle.
    [[nodiscard]] bool awaiting_power_cycle() const {
        return static_cast<bool>(printer_back_);
    }

    // RoutineHost
    void prompt(const calibration::RoutineAction& action, std::function<void()> answered) override;
    void keep_resume_point(std::optional<calibration::ResumePoint> point) override;
    void keep_armed(bool armed, const std::string& routine, size_t variant) override;
    [[nodiscard]] bool firmware_waits_for(const std::string& routine,
                                          size_t variant) const override;
    void when_printer_back(std::function<void()> back) override;
    void cancel() override;

  private:
    enum class Mode : uint8_t { Intro, Running, Resume, Ended };

    bool load(const std::string& step_id);
    void show_screen();
    void publish_intro();
    void set_mode(Mode mode);
    void on_progress(const calibration::StepProgress& p);
    void on_done(calibration::StepOutcome outcome);
    void watch_printer();
    void on_printer_state();
    void release_step();
    /// RESTART: the only thing that clears a firmware hold (FirmwareHold::Arms).
    void restart_klipper_to_clear();

    void add_int(helix::Subject& subject, int initial, std::string name);
    void add_string(helix::Subject& subject, char* buf, size_t size, std::string name);
    void set_text(helix::Subject& subject, const std::string& text);

    Mode mode_ = Mode::Intro;
    std::optional<calibration::Routine> routine_;
    calibration::StepInfo info_;
    int variant_ = 0;
    /// The action a resume starts from.
    size_t resume_at_ = 0;
    std::unique_ptr<calibration::ScriptedStep> step_;
    std::unique_ptr<calibration::StepContext> ctx_;
    std::function<void()> answered_;
    std::function<void()> printer_back_;
    calibration::PowerCycleLatch latch_;
    ObserverGuard klippy_obs_;
    ObserverGuard connection_obs_;
    calibration::StageHolds holds_;

    static constexpr size_t kShortLen = 96;
    static constexpr size_t kLongLen = 256;
    SubjectManager subjects_;
    std::deque<std::string> names_;
    helix::Subject page_;
    helix::Subject title_;
    char title_buf_[kShortLen]{};
    helix::Subject desc_;
    char desc_buf_[kLongLen]{};
    helix::Subject warning_;
    char warning_buf_[kLongLen]{};
    helix::Subject has_warning_;
    helix::Subject last_;
    char last_buf_[kShortLen]{};
    helix::Subject variant_count_;
    helix::Subject variant_subj_;
    std::array<helix::Subject, kMaxVariants> variant_labels_{};
    char variant_bufs_[kMaxVariants][kShortLen]{};
    helix::Subject time_;
    char time_buf_[kShortLen]{};
    helix::Subject step_count_;
    helix::Subject micro_hidden_;
    std::array<helix::Subject, calibration::kRoutineIntroSteps> steps_{};
    char step_bufs_[calibration::kRoutineIntroSteps][kLongLen]{};
    helix::Subject power_cycle_;
    helix::Subject loud_;
    helix::Subject art_;
    helix::Subject busy_subj_;
    helix::Subject phase_;
    char phase_buf_[kLongLen]{};
    helix::Subject detail_;
    char detail_buf_[kLongLen]{};
    helix::Subject progress_;
    helix::Subject stop_hidden_;
    helix::Subject primary_;
    char primary_buf_[kShortLen]{};
    helix::Subject primary_hidden_;
};

CalibrationRoutineOverlay& get_calibration_routine_overlay();

/// Registers the routine screen's callbacks and the Calibration screen's
/// on_firmware_routine_clicked, and picks a power-cycled routine back up when
/// the history loads its resume point. Startup, before XML.
void init_calibration_routine_handlers();

} // namespace helix::ui
