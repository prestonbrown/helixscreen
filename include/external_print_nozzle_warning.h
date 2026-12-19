// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A print another client started (a slicer, Mainsail, Fluidd, Moonraker's job
// queue) skips this screen's start checks, so a file sliced for another nozzle
// size would run unannounced. This asks the user once per such job, on the same
// rule the start checks use (fit_check.h), and never stops or pauses anything
// on its own.

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "file_analysis.h"
#include "fit_check.h"
#include "moonraker_types.h"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {

class IMoonrakerAPI;

/// Whether a started job gets the nozzle question: another client started it,
/// and no job is already being asked about. @p job_id is the job history added.
[[nodiscard]] bool should_ask_about_external_job(bool screen_started, const std::string& job_id,
                                                 const std::string& asked_job_id);

/// The nozzle-size findings of a file on the connected printer, from the plugin's
/// record when it holds one, else Moonraker's metadata. Empty when the machine,
/// or either side's nozzle size, is unknown.
[[nodiscard]] std::vector<FitFinding>
external_job_nozzle_findings(const std::optional<FitMachine>& machine,
                             const std::optional<FitFile>& record,
                             const std::optional<FileMetadata>& metadata);

/// What the printer is running now, as this screen sees it.
struct RunningJob {
    bool in_progress = false;
    std::string filename;
    int elapsed_s = 0; ///< wall-clock seconds since the job started
};

/// The running job from PrinterState; the question's default source.
[[nodiscard]] RunningJob running_job_now();

/// Whether the job running now is the one a question was asked about: the same file,
/// started about as long ago as the question's own clock says. Any doubt is "no".
/// @p asked_filename and @p asked_elapsed_s are the file and the job's age when the
/// question opened, @p since_asked_s the seconds the question has been open.
[[nodiscard]] bool same_job_still_running(const RunningJob& now, const std::string& asked_filename,
                                          int asked_elapsed_s, int since_asked_s);

class ExternalPrintNozzleWarning {
  public:
    using RunningJobFn = std::function<RunningJob()>;
    /// @p cancel_print is the app's own print-cancel path, run when the user
    /// answers the question with Cancel Print and the same job is still running
    /// (@p running_job tells; the default reads PrinterState).
    ExternalPrintNozzleWarning(IMoonrakerAPI* api, std::function<void()> cancel_print,
                               RunningJobFn running_job = running_job_now);
    ~ExternalPrintNozzleWarning();

    ExternalPrintNozzleWarning(const ExternalPrintNozzleWarning&) = delete;
    ExternalPrintNozzleWarning& operator=(const ExternalPrintNozzleWarning&) = delete;

    /// History added @p job_id for @p filename, a job this screen did not start.
    /// Main thread.
    void on_external_job(const std::string& job_id, const std::string& filename);

    /// Open the question for @p job_id (running @p filename) about @p mismatches (at
    /// least one), replacing one still open. Main thread.
    void ask(const std::string& job_id, const std::string& filename,
             const std::vector<FitFinding>& mismatches);

    /// The reading of @p job_id's file finished. Dropped unless that job is still the
    /// one being asked about. Main thread.
    void on_facts(const std::string& job_id, const std::string& filename,
                  const std::optional<FitFile>& record,
                  const std::optional<FileMetadata>& metadata);

    /// The connection to the printer dropped: the job may have ended and another begun
    /// unseen, so the question closes and nothing is asked until a new job is added.
    void on_connection_lost();

    /// History finished @p job_id: its question, if open, goes away. Main thread.
    void on_job_finished(const std::string& job_id);

  private:
    void close();
    void cancel_if_same_job(const std::string& job_id);

    IMoonrakerAPI* api_;
    std::function<void()> cancel_print_;
    RunningJobFn running_job_;
    AsyncLifetimeGuard lifetime_;
    /// The last job asked about, kept after it ends so a repeated event stays quiet.
    std::string asked_job_id_;
    /// The job whose facts are being read or whose question is open; empty otherwise.
    std::string live_job_id_;
    /// The file of the job in live_job_id_, and the job's age when its question opened.
    std::string live_filename_;
    int asked_elapsed_s_ = 0;
    std::chrono::steady_clock::time_point asked_at_{};
    ui::WidgetRef dialog_;
    ObserverGuard connection_observer_;
};

} // namespace helix
