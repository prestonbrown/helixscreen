// SPDX-License-Identifier: GPL-3.0-or-later

#include "load_cell_runner.h"

#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "filament_op_heater.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "panel_widget_manager.h"
#include "printer_calibration_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "setting_rules.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::ui {

using load_cell::Actions;
using load_cell::EndReason;
using load_cell::Flow;
using load_cell::Problem;
using load_cell::Stage;

namespace {

constexpr const char* kLogTag = "[LoadCell]";
constexpr const char* kResponseHandler = "load_cell_live";

const char* refusal_message(LoadCellRefusal refusal) {
    switch (refusal) {
    case LoadCellRefusal::Ok:
        break;
    case LoadCellRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case LoadCellRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    }
    return "";
}

std::string problem_message(const Flow& f) {
    switch (f.problem()) {
    case Problem::None:
        break;
    case Problem::Firmware:
        return f.error();
    case Problem::Saturated:
        return lv_tr("Too much load: the sensor is at its limit.");
    case Problem::Unchanged:
        return lv_tr("The reading did not change. Check that the weight rests on the bed.");
    case Problem::TooLight:
        return f.needed_grams() > 0
                   ? fmt::format(fmt::runtime(lv_tr("Too light for this printer. Use at least "
                                                    "{} g.")),
                                 f.needed_grams())
                   : std::string(lv_tr("Too light for this printer. Use a heavier weight."));
    case Problem::ReadingMoved:
        return lv_tr("The reading moved. Set the weight down again and retry.");
    case Problem::NoAnswer:
        return lv_tr("The printer gave no reading. Try again.");
    case Problem::SaveFailed:
        return f.error().empty()
                   ? std::string(lv_tr("Could not save"))
                   : fmt::format("{}: {}", lv_tr("Could not save"), lv_tr(f.error().c_str()));
    case Problem::StillUncalibrated:
        return lv_tr("Saved, but the printer still says the load cell is not calibrated.");
    }
    return {};
}

} // namespace

LoadCellRunner* get_load_cell_runner() {
    return PanelWidgetManager::instance().shared_resource<LoadCellRunner>();
}

LoadCellRunner::LoadCellRunner(PrinterState& state) : state_(state) {}

LoadCellRunner::~LoadCellRunner() {
    before_disconnect();
    lifetime_.invalidate();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void LoadCellRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_, 0, "load_cell_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(busy_, 0, "load_cell_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(has_problem_, 0, "load_cell_has_problem", subjects_);
    UI_MANAGED_SUBJECT_INT(has_refusal_, 0, "load_cell_has_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(primary_hidden_, 0, "load_cell_primary_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(back_hidden_, 0, "load_cell_back_hidden", subjects_);
    UI_MANAGED_SUBJECT_STRING(now_.subject, now_.buf, "", "load_cell_now", subjects_);
    UI_MANAGED_SUBJECT_STRING(refusal_text_.subject, refusal_text_.buf, "",
                              "load_cell_refusal_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(title_.subject, title_.buf, "", "load_cell_title", subjects_);
    UI_MANAGED_SUBJECT_STRING(detail_.subject, detail_.buf, "", "load_cell_detail", subjects_);
    UI_MANAGED_SUBJECT_STRING(problem_text_.subject, problem_text_.buf, "", "load_cell_problem",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(back_.subject, back_.buf, "", "load_cell_back", subjects_);
    UI_MANAGED_SUBJECT_STRING(primary_.subject, primary_.buf, "", "load_cell_primary", subjects_);
    subjects_initialized_ = true;
}

void LoadCellRunner::before_disconnect() {
    leave();
}

bool LoadCellRunner::job_holds() const {
    return job_holds_machine(state_.print_state().get_print_lifecycle());
}

LoadCellRefusal LoadCellRunner::can_start() const {
    if (job_holds()) {
        return LoadCellRefusal::JobHoldsMachine;
    }
    if (!printer_reachable(state_) || applier_.busy() || save_watch_.in_flight()) {
        return LoadCellRefusal::NotReady;
    }
    return LoadCellRefusal::Ok;
}

void LoadCellRunner::prepare_setup() {
    if (!subjects_initialized_ || (flow_ && flow_->stage() == Stage::Saving)) {
        return;
    }
    flow_.reset();
    const int calibrated = state_.calibration_state().load_cell_calibrated();
    now_.set(calibrated == 1 ? lv_tr("Calibrated") : lv_tr("Not calibrated"));
    const auto refusal = can_start();
    refusal_text_.set(refusal_message(refusal));
    lv_subject_set_int(&has_refusal_, refusal == LoadCellRefusal::Ok ? 0 : 1);
    publish();
}

LoadCellRefusal LoadCellRunner::start() {
    if (flow_) {
        return LoadCellRefusal::NotReady;
    }
    const auto refusal = can_start();
    refusal_text_.set(refusal_message(refusal));
    lv_subject_set_int(&has_refusal_, refusal == LoadCellRefusal::Ok ? 0 : 1);
    if (refusal != LoadCellRefusal::Ok) {
        spdlog::info("{} Start refused ({})", kLogTag, static_cast<int>(refusal));
        return refusal;
    }
    ++flow_gen_;
    flow_.emplace();
    flow_->begin();
    watch(true);
    publish();
    read_tare_config();
    return refusal;
}

void LoadCellRunner::bed_is_empty() {
    if (flow_ && can_start() == LoadCellRefusal::Ok) {
        listen();
        step(flow_->bed_is_empty());
    }
}

void LoadCellRunner::weigh(int grams) {
    if (flow_ && can_start() == LoadCellRefusal::Ok) {
        spdlog::info("{} Weighing {} g", kLogTag, grams);
        step(flow_->weigh(grams));
    }
}

void LoadCellRunner::save() {
    if (!flow_) {
        return;
    }
    if (const auto refusal = can_start(); refusal != LoadCellRefusal::Ok) {
        spdlog::info("{} Save refused ({})", kLogTag, static_cast<int>(refusal));
        problem_text_.set(refusal_message(refusal));
        lv_subject_set_int(&has_problem_, 1);
        return;
    }
    step(flow_->save());
}

void LoadCellRunner::leave() {
    if (flow_) {
        step(flow_->leave());
        // A save under way still reports into the flow.
        if (flow_->stage() != Stage::Saving) {
            stop_listening();
            watch(false);
        }
    }
}

void LoadCellRunner::step(const Actions& a) {
    if (a.abort) {
        send_abort();
    }
    if (!a.command.empty()) {
        send(a.command);
    }
    if (a.save_config) {
        save_config();
    }
    if (a.write) {
        write_config(*a.write);
    }
    publish();
}

void LoadCellRunner::send_abort() {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        spdlog::info("{} ABORT", kLogTag);
        api->execute_gcode("ABORT", nullptr, nullptr, /*timeout_ms=*/0, /*silent=*/true);
    }
}

void LoadCellRunner::send(const std::string& command) {
    auto finished = [this, gen = flow_gen_](bool ok, const std::string& error) {
        if (flow_ && gen == flow_gen_) {
            step(flow_->command_done(ok, error));
        }
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        finished(false, lv_tr("The printer is not ready."));
        return;
    }
    spdlog::info("{} {}", kLogTag, command);
    api->execute_gcode(
        command, lifetime_.bg_cb("LoadCellRunner::gcode_ok", [finished]() { finished(true, ""); }),
        lifetime_.bg_cb("LoadCellRunner::gcode_err",
                        [finished](const MoonrakerError& e) {
                            spdlog::warn("{} Command failed: {}", kLogTag, e.message);
                            finished(false, e.message);
                        }),
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/true);
}

void LoadCellRunner::listen() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || listening_on_ == api) {
        return;
    }
    stop_listening();
    api->register_method_callback("notify_gcode_response", kResponseHandler,
                                  [tok = lifetime_.token(), this](const nlohmann::json& msg) {
                                      for_each_gcode_response_line(
                                          msg, [&](const std::string& line) {
                                              tok.defer("LoadCellRunner::line", [this, line]() {
                                                  if (flow_) {
                                                      flow_->line(line);
                                                  }
                                              });
                                          });
                                  });
    listening_on_ = api;
}

void LoadCellRunner::stop_listening() {
    if (listening_on_ && listening_on_ == get_moonraker_api()) {
        listening_on_->unregister_method_callback("notify_gcode_response", kResponseHandler);
    }
    listening_on_ = nullptr;
}

void LoadCellRunner::read_tare_config() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->get_client().send_jsonrpc(
        "printer.objects.query",
        nlohmann::json{
            {"objects",
             {{"configfile", json_util::string_array({"settings"})},
              {load_cell::kSection, json_util::string_array({"reference_tare_counts"})}}}},
        lifetime_.bg_cb("LoadCellRunner::tare_config",
                        [this, gen = flow_gen_](const nlohmann::json& response) {
                            const auto* settings = json_util::find_path(
                                response, "result", "status", "configfile", "settings");
                            if (!flow_ || gen != flow_gen_ || !settings) {
                                return;
                            }
                            const auto single = [](const nlohmann::json* section) {
                                const auto* value =
                                    section
                                        ? json_util::find_member(*section, "reference_tare_counts")
                                        : nullptr;
                                return !value || load_cell::holds_single_tare(*value);
                            };
                            flow_->set_single_tare_config(
                                single(json_util::find_member(*settings, load_cell::kSection)) &&
                                single(json_util::find_path(response, "result", "status",
                                                            load_cell::kSection)));
                        }),
        lifetime_.bg_cb("LoadCellRunner::tare_config_error", [](const MoonrakerError& e) {
            spdlog::warn("{} Could not read the config: {}", kLogTag, e.message);
        }));
}

void LoadCellRunner::save_config() {
    save_watch_.begin(
        get_moonraker_api(), lv_tr("Saving the load cell calibration..."),
        [this, gen = flow_gen_]() {
            if (flow_ && gen == flow_gen_) {
                verify();
            }
        },
        [this, gen = flow_gen_](const std::string& error) {
            if (flow_ && gen == flow_gen_) {
                flow_->saved(false, error);
                publish();
            }
        });
}

void LoadCellRunner::write_config(const load_cell::DirectWrite& write) {
    using system::ConfigEdit;
    const std::string per_gram = fmt::format("{:.5f}", write.counts_per_gram);
    const std::string tare = fmt::format("{}", write.reference_tare_counts);
    spdlog::info("{} Writing counts_per_gram {}, reference_tare_counts {}", kLogTag, per_gram,
                 tare);
    auto change = settings_apply::rules::restart_only(
        load_cell::kSection,
        {{ConfigEdit::Type::ADD_KEY, "counts_per_gram", per_gram},
         {ConfigEdit::Type::ADD_KEY, "reference_tare_counts", tare}},
        {{load_cell::kSection, "counts_per_gram", per_gram},
         {load_cell::kSection, "reference_tare_counts", tare}});
    auto done = [this, gen = flow_gen_](const settings_apply::Result& r) {
        if (!flow_ || gen != flow_gen_) {
            return;
        }
        if (r.outcome == settings_apply::Outcome::Applied) {
            verify();
            return;
        }
        flow_->saved(false, r.error);
        publish();
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !applier_.apply(*api, std::move(change), done)) {
        lifetime_.token().defer("LoadCellRunner::save_not_sent", [this, gen = flow_gen_]() {
            if (flow_ && gen == flow_gen_) {
                flow_->saved(false, "");
                publish();
            }
        });
    }
}

void LoadCellRunner::verify() {
    auto answer = [this, gen = flow_gen_](bool calibrated) {
        if (!flow_ || gen != flow_gen_ || flow_->stage() != Stage::Saving) {
            return;
        }
        flow_->verified(calibrated);
        if (calibrated) {
            record_history();
        }
        stop_listening();
        publish();
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        answer(false);
        return;
    }
    api->get_client().send_jsonrpc(
        "printer.objects.query",
        nlohmann::json{
            {"objects", {{load_cell::kSection, json_util::string_array({"is_calibrated"})}}}},
        lifetime_.bg_cb("LoadCellRunner::verify",
                        [answer](const nlohmann::json& response) {
                            const auto* probe = json_util::find_path(response, "result", "status",
                                                                     load_cell::kSection);
                            answer(probe && json_util::safe_bool(*probe, "is_calibrated", false));
                        }),
        lifetime_.bg_cb("LoadCellRunner::verify_error",
                        [answer](const MoonrakerError&) { answer(false); }));
}

void LoadCellRunner::record_history() const {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(
            *api, "load_cell", fmt::format("{} g", flow_->grams()),
            {{"counts_per_gram", fmt::format("{:.5f}", flow_->counts_per_gram())}});
    }
}

void LoadCellRunner::watch(bool on) {
    lifecycle_observer_.reset();
    connection_observer_.reset();
    klippy_observer_.reset();
    if (!on) {
        return;
    }
    using Self = LoadCellRunner;
    const SubjectLifetime life = state_.get_subjects_lifetime();
    lifecycle_observer_ = observe<int>(
        state_.print_state().get_print_lifecycle_subject(), this,
        [](Self* self, int) {
            if (self->flow_ && self->job_holds()) {
                self->step(self->flow_->job_started());
            }
        },
        life);
    const auto lost = [](Self* self, int) {
        if (self->flow_ && !printer_reachable(self->state_)) {
            self->step(self->flow_->connection_lost());
        }
    };
    connection_observer_ = observe<int>(
        state_.network_state().get_printer_connection_state_subject(), this, lost, life);
    klippy_observer_ =
        observe<int>(state_.network_state().get_klippy_state_subject(), this, lost, life);
}

void LoadCellRunner::publish() {
    if (!subjects_initialized_) {
        return;
    }
    const Stage stage = flow_ ? flow_->stage() : Stage::Setup;
    std::string title;
    std::string detail;
    std::string primary;
    std::string back = lv_tr("Stop");
    switch (stage) {
    case Stage::Setup:
        break;
    case Stage::Empty:
        title = lv_tr("Empty the bed");
        detail = lv_tr("Take everything off the bed, then leave it alone while the printer "
                       "reads it.");
        primary = lv_tr("Bed is empty");
        break;
    case Stage::Place:
        title = lv_tr("Place the weight");
        detail = lv_tr("Set it down in the middle of the bed, then enter what it weighs.");
        primary = lv_tr("Enter weight");
        break;
    case Stage::Result:
        title = lv_tr("Measured");
        detail = fmt::format(fmt::runtime(lv_tr("Measured with {} g. Saving restarts Klipper.")),
                             flow_->grams());
        primary = lv_tr("Save");
        back = lv_tr("Close");
        break;
    case Stage::Saving:
        title = lv_tr("Saving");
        break;
    case Stage::Saved:
        title = lv_tr("Saved");
        detail = lv_tr("The load cell is calibrated.");
        primary = lv_tr("Done");
        break;
    case Stage::Ended:
        title = lv_tr("Calibration stopped");
        detail = flow_->end_reason() == EndReason::JobStarted
                     ? lv_tr("A print started.")
                     : lv_tr("The connection to the printer dropped.");
        primary = lv_tr("Done");
        break;
    }
    title_.set(title);
    detail_.set(detail);
    const std::string problem = flow_ ? problem_message(*flow_) : std::string();
    problem_text_.set(problem);
    lv_subject_set_int(&has_problem_, problem.empty() ? 0 : 1);
    lv_subject_set_int(&busy_, flow_ && flow_->busy() ? 1 : 0);
    back_.set(back);
    primary_.set(primary);
    lv_subject_set_int(&back_hidden_,
                       stage == Stage::Saving || stage == Stage::Saved || stage == Stage::Ended);
    lv_subject_set_int(&primary_hidden_, primary.empty());
    // Last: the page the stage shows is complete when it appears.
    lv_subject_set_int(&stage_, static_cast<int>(stage));
}

} // namespace helix::ui
