// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A print another client started (a slicer, Mainsail, Fluidd, Moonraker's job
// queue) skips this screen's start checks, so a file sliced for another nozzle
// size would run unannounced. This asks the user once per such job, on the same
// rule the start checks use (fit_check.h), and never stops or pauses anything
// on its own.

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "file_analysis.h"
#include "fit_check.h"
#include "moonraker_types.h"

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

class ExternalPrintNozzleWarning {
  public:
    /// @p cancel_print is the app's own print-cancel path, run when the user
    /// answers the question with Cancel Print.
    ExternalPrintNozzleWarning(IMoonrakerAPI* api, std::function<void()> cancel_print);
    ~ExternalPrintNozzleWarning();

    ExternalPrintNozzleWarning(const ExternalPrintNozzleWarning&) = delete;
    ExternalPrintNozzleWarning& operator=(const ExternalPrintNozzleWarning&) = delete;

    /// History added @p job_id for @p filename, a job this screen did not start.
    /// Main thread.
    void on_external_job(const std::string& job_id, const std::string& filename);

    /// Open the question for @p job_id about @p mismatches (at least one), replacing
    /// one still open. Main thread.
    void ask(const std::string& job_id, const std::vector<FitFinding>& mismatches);

    /// History finished @p job_id: its question, if open, goes away. Main thread.
    void on_job_finished(const std::string& job_id);

  private:
    void on_facts(const std::string& job_id, const std::string& filename,
                  const std::optional<FitFile>& record,
                  const std::optional<FileMetadata>& metadata);
    void show(const std::string& job_id, const FitFinding& finding);
    void close();

    IMoonrakerAPI* api_;
    std::function<void()> cancel_print_;
    AsyncLifetimeGuard lifetime_;
    /// The last job asked about, kept after it ends so a repeated event stays quiet.
    std::string asked_job_id_;
    /// The job whose facts are being read or whose question is open; empty otherwise.
    std::string live_job_id_;
    ui::WidgetRef dialog_;
};

} // namespace helix
