// SPDX-License-Identifier: GPL-3.0-or-later

#include "external_print_nozzle_warning.h"

#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "i_moonraker_sub_apis.h"
#include "print_start_inputs.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

namespace helix {

bool should_ask_about_external_job(bool screen_started, const std::string& job_id,
                                   const std::string& asked_job_id) {
    return !screen_started && !job_id.empty() && job_id != asked_job_id;
}

std::vector<FitFinding> external_job_nozzle_findings(const std::optional<FitMachine>& machine,
                                                     const std::optional<FitFile>& record,
                                                     const std::optional<FileMetadata>& metadata) {
    if (!machine) {
        return {};
    }
    return fit_nozzle_mismatches(
        *machine, fit_file_from_sources(record, nullptr, metadata, std::nullopt, {}));
}

RunningJob running_job_now() {
    RunningJob job;
    // RAW_PRINT_STATE_OK: the printer's own report, since a start from another app never
    // sets this screen's workflow flag.
    const auto state = get_printer_state().print_state().get_print_job_state();
    job.in_progress = state == PrintJobState::PRINTING || state == PrintJobState::PAUSED;
    return job;
}

ExternalPrintNozzleWarning::ExternalPrintNozzleWarning(IMoonrakerAPI* api,
                                                       std::function<void()> cancel_print,
                                                       RunningJobFn running_job)
    : api_(api), cancel_print_(std::move(cancel_print)), running_job_(std::move(running_job)) {
    if (api_ != nullptr) {
        PrinterState& state = get_printer_state();
        connection_observer_ = ui::observe<int>(
            state.network_state().get_printer_connection_state_subject(), this,
            [](ExternalPrintNozzleWarning* self, int connection) {
                if (connection != static_cast<int>(ConnectionState::CONNECTED)) {
                    self->on_connection_lost();
                }
            },
            state.get_subjects_lifetime());
    }
}

ExternalPrintNozzleWarning::~ExternalPrintNozzleWarning() {
    close();
}

void ExternalPrintNozzleWarning::on_external_job(const std::string& job_id,
                                                 const std::string& filename) {
    if (!should_ask_about_external_job(false, job_id, asked_job_id_) || api_ == nullptr ||
        filename.empty()) {
        return;
    }
    asked_job_id_ = job_id;
    live_job_id_ = job_id;
    live_filename_ = filename;
    spdlog::info("[ExternalPrintNozzle] Job {} '{}' started elsewhere; reading its nozzle size",
                 job_id, filename);

    // The file's nozzle is read from two sources, each answering on its own.
    struct Facts {
        std::optional<FitFile> record;
        std::optional<FileMetadata> metadata;
        int outstanding = 0;
    };
    auto facts = std::make_shared<Facts>();
    auto settled = [this, facts, job_id, filename]() {
        if (--facts->outstanding == 0) {
            on_facts(job_id, filename, facts->record, facts->metadata);
        }
    };

    const bool ask_plugin =
        file_analysis_source(get_printer_state().plugin_status_state().plugin_feature(
                                 kFileAnalysisFeature, kFileAnalysisMinVersion),
                             filename) == FileAnalysisSource::Plugin;
    facts->outstanding = ask_plugin ? 2 : 1;

    api_->files().get_file_metadata(
        filename,
        lifetime_.bg_cb("ExternalPrintNozzle::metadata",
                        [facts, settled](const FileMetadata& metadata) {
                            facts->metadata = metadata;
                            settled();
                        }),
        lifetime_.bg_cb("ExternalPrintNozzle::metadata_failed",
                        [settled, filename](const MoonrakerError& error) {
                            spdlog::debug("[ExternalPrintNozzle] No metadata for {}: {}", filename,
                                          error.message);
                            settled();
                        }),
        /*silent=*/true);

    if (ask_plugin) {
        request_file_analysis(
            api_, filename,
            lifetime_.bg_cb(
                "ExternalPrintNozzle::analysis", [facts, settled](FileAnalysisReply reply) {
                    if (reply.status == FileAnalysisReply::Status::Ready && reply.record) {
                        facts->record = reply.record->fit;
                    }
                    settled();
                }));
    }
}

void ExternalPrintNozzleWarning::on_facts(const std::string& job_id, const std::string& filename,
                                          const std::optional<FitFile>& record,
                                          const std::optional<FileMetadata>& metadata) {
    // The job ended while its file was being read.
    if (live_job_id_ != job_id) {
        return;
    }
    const std::vector<FitFinding> mismatches =
        external_job_nozzle_findings(current_fit_machine(), record, metadata);
    if (mismatches.empty()) {
        spdlog::debug("[ExternalPrintNozzle] Job {} '{}': no nozzle mismatch to report", job_id,
                      filename);
        live_job_id_.clear();
        return;
    }
    ask(job_id, filename, mismatches);
}

void ExternalPrintNozzleWarning::ask(const std::string& job_id, const std::string& filename,
                                     const std::vector<FitFinding>& mismatches) {
    close();
    live_job_id_ = job_id;
    live_filename_ = filename;

    spdlog::info("[ExternalPrintNozzle] Job {}: {} nozzle mismatch(es), first: file {:g} mm, "
                 "printer {:g} mm",
                 job_id, mismatches.size(), mismatches.front().value, mismatches.front().limit);

    ui::ConfirmOptions options;
    options.cancel_text = lv_tr("Keep Printing");
    options.destructive = true;
    options.owner_token = lifetime_.token();
    options.on_cancel = [this]() {
        spdlog::info("[ExternalPrintNozzle] Keep printing");
        dialog_.reset();
    };
    options.on_dismiss = [this]() {
        spdlog::info("[ExternalPrintNozzle] Dismissed; the print keeps running");
        dialog_.reset();
    };
    dialog_ = ui::modal_confirm(
        lv_tr("Sliced for a Different Setup"), fit_nozzle_mismatch_text(mismatches).c_str(),
        ModalSeverity::Warning, lv_tr("Cancel Print"),
        [this, job_id]() {
            dialog_.reset();
            cancel_if_same_job(job_id);
        },
        options);
}

void ExternalPrintNozzleWarning::cancel_if_same_job(const std::string& job_id) {
    if (live_job_id_ != job_id) {
        spdlog::info("[ExternalPrintNozzle] Job {} already ended; nothing to cancel", job_id);
        return;
    }
    // The finished and added events can be missed (a dropped connection) and the
    // file's name need not match history's (a copy this app rewrote), so the running
    // job is identified by Moonraker's own record: the newest job must be this one,
    // still in progress. Anything else, including no answer, cancels nothing.
    auto refuse = [this, job_id](const char* why) {
        spdlog::warn("[ExternalPrintNozzle] Job {} '{}': {}; not cancelling", job_id,
                     live_filename_, why);
        live_job_id_.clear();
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            lv_tr("The print changed while you were deciding, so nothing was canceled."), 5000);
    };
    if (api_ == nullptr) {
        refuse("no printer connection");
        return;
    }
    if (!(running_job_ ? running_job_() : RunningJob{}).in_progress) {
        refuse("nothing is printing");
        return;
    }
    api_->history().get_history_list(
        1, 0, 0.0, 0.0,
        lifetime_.bg_cb("ExternalPrintNozzle::newest_job",
                        [this, job_id, refuse](const std::vector<PrintHistoryJob>& jobs, uint64_t) {
                            if (live_job_id_ != job_id) {
                                return; // the job ended or the connection dropped meanwhile
                            }
                            if (jobs.empty() || jobs.front().job_id != job_id ||
                                jobs.front().status != PrintJobStatus::IN_PROGRESS) {
                                refuse("history's newest job is another one or has ended");
                                return;
                            }
                            spdlog::info("[ExternalPrintNozzle] Cancelling job {} at the user's "
                                         "request",
                                         job_id);
                            if (cancel_print_) {
                                cancel_print_();
                            }
                        }),
        lifetime_.bg_cb("ExternalPrintNozzle::newest_job_failed",
                        [this, job_id, refuse](const MoonrakerError& error) {
                            if (live_job_id_ == job_id) {
                                spdlog::debug("[ExternalPrintNozzle] History: {}", error.message);
                                refuse("history did not answer");
                            }
                        }));
}

void ExternalPrintNozzleWarning::on_connection_lost() {
    if (live_job_id_.empty() && !dialog_.get()) {
        return;
    }
    spdlog::info("[ExternalPrintNozzle] Connection lost; dropping the question for job {}",
                 live_job_id_);
    live_job_id_.clear();
    close();
}

void ExternalPrintNozzleWarning::on_job_finished(const std::string& job_id) {
    if (live_job_id_ != job_id) {
        return;
    }
    live_job_id_.clear();
    close();
}

void ExternalPrintNozzleWarning::close() {
    if (lv_obj_t* dialog = dialog_.get()) {
        dialog_.reset();
        Modal::hide(dialog);
    }
}

} // namespace helix
