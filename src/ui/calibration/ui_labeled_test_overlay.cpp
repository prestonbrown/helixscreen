// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_labeled_test_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_nav.h"
#include "ui_panel_print_status.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "filament_database.h"
#include "json_utils.h"
#include "moonraker_history_api.h"
#include "pa_tower_start.h"
#include "print_area.h"
#include "print_history_manager.h"
#include "print_job_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kDbNamespace = "helix-screen";
/// The jobs of the printer's history looked through for the test's own.
constexpr int kHistoryJobs = 50;
/// How far the first labeled piece's place in the file and the reported progress may differ.
constexpr int kProgressMargin = 2;
constexpr int kFullFactor = 100;

/// RAW_PRINT_STATE_OK: the printer's own job, whoever started it.
PrintJobState job_state() {
    return get_printer_state().print_state().get_print_job_state();
}

bool prints_file(const std::string& filename) {
    return get_printer_state().print_state().get_effective_print_filename().find(filename) !=
           std::string::npos;
}

/// The newest of @p jobs, which come newest first, that printed @p filename.
const PrintHistoryJob* newest_of(const std::vector<PrintHistoryJob>& jobs,
                                 const std::string& filename) {
    const auto it = std::find_if(jobs.begin(), jobs.end(), [&filename](const auto& job) {
        return job.filename.find(filename) != std::string::npos;
    });
    return it == jobs.end() ? nullptr : &*it;
}

bool full_factors() {
    auto& motion = get_printer_state().motion_state();
    return lv_subject_get_int(motion.get_speed_factor_subject()) == kFullFactor &&
           lv_subject_get_int(motion.get_flow_factor_subject()) == kFullFactor;
}

std::string range_changed_text() {
    return lv_tr("A limit of the printer changed, and the range with it. Check it, then print "
                 "again.");
}

/// The labeled test @p e's widget is part of. Its callbacks are named in that kind of screen only.
LabeledTestOverlay* test_of(lv_event_t* e) {
    return static_cast<LabeledTestOverlay*>(OverlayBase::from_event(e));
}

} // namespace

LabeledTestOverlay::LabeledTestOverlay(Test test)
    : test_(std::move(test)),
      printer_(get_printer_state(), {[this]() {
                                         if (print_) {
                                             print_->started = true;
                                             check_print();
                                             store_run();
                                         }
                                     },
                                     [this]() { publish(); },
                                     [this](const std::string& reason) { on_start_failed(reason); },
                                     [this](PrintJobState state) { on_ended(state); }}) {}

void LabeledTestOverlay::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    const auto add_int = [this](helix::Subject& subject, const char* name) {
        UI_MANAGED_SUBJECT_INT(subject, 0, (std::string(test_.prefix) + name).c_str(), subjects_);
    };
    const auto add_text = [this](helix::Subject& subject, char* buf, size_t size,
                                 const char* name) {
        UI_MANAGED_SUBJECT_STRING_N(subject, buf, size, "",
                                    (std::string(test_.prefix) + name).c_str(), subjects_);
    };
    add_int(stage_subject_, "_stage");
    add_int(busy_, "_busy");
    add_int(refusal_, "_refusal");
    add_int(has_error_, "_has_error");
    add_int(preset_, "_preset");
    add_int(has_lanes_, "_has_lanes");
    add_int(lane_color_, "_lane_color");
    add_int(has_run_, "_has_run");
    add_text(lane_text_, lane_buf_, sizeof(lane_buf_), "_lane_text");
    add_text(message_, message_buf_, sizeof(message_buf_), "_message");
    add_text(low_, low_buf_, sizeof(low_buf_), "_low");
    add_text(high_, high_buf_, sizeof(high_buf_), "_high");
    add_text(source_, source_buf_, sizeof(source_buf_), "_source");
    add_text(time_, time_buf_, sizeof(time_buf_), "_time");
    add_text(filament_, filament_buf_, sizeof(filament_buf_), "_filament");
    add_text(primary_, primary_buf_, sizeof(primary_buf_), "_primary");
    init_test_subjects();
    subjects_initialized_ = true;

    AmsState& ams = AmsState::instance();
    lanes_observer_ = observe<int>(
        ams.get_slots_version_subject(), this,
        [](LabeledTestOverlay* self, int) { self->publish_if_visible(); },
        ams.get_subjects_lifetime());
    PrinterState& state = get_printer_state();
    lifecycle_observer_ = observe_print_lifecycle(
        state.print_state().get_print_lifecycle_subject(), this,
        [](LabeledTestOverlay* self, PrintState) { self->publish_if_visible(); },
        state.get_subjects_lifetime());
    duration_observer_ = observe<int>(
        state.print_state().get_print_duration_subject(), this,
        [](LabeledTestOverlay* self, int) { self->check_print(); }, state.get_subjects_lifetime());
    progress_observer_ = observe<int>(
        state.print_state().get_print_progress_subject(), this,
        [](LabeledTestOverlay* self, int) { self->check_print(); }, state.get_subjects_lifetime());
    speed_observer_ = observe<int>(
        state.motion_state().get_speed_factor_subject(), this,
        [](LabeledTestOverlay* self, int) { self->check_print(); }, state.get_subjects_lifetime());
    flow_observer_ = observe<int>(
        state.motion_state().get_flow_factor_subject(), this,
        [](LabeledTestOverlay* self, int) { self->check_print(); }, state.get_subjects_lifetime());
}

void LabeledTestOverlay::deinit_subjects() {
    lanes_observer_.reset();
    lifecycle_observer_.reset();
    duration_observer_.reset();
    progress_observer_.reset();
    speed_observer_.reset();
    flow_observer_.reset();
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void LabeledTestOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_labeled_test_preset",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->select_preset(event_user_int(e).value_or(0));
             }
         }},
        {"on_labeled_test_lane",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->pick_lane(lv_event_get_current_target_obj(e));
             }
         }},
        {"on_labeled_test_low_step",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->step_end(End::Low, event_user_int(e).value_or(0));
             }
         }},
        {"on_labeled_test_high_step",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->step_end(End::High, event_user_int(e).value_or(0));
             }
         }},
        {"on_labeled_test_low_type",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->type_end(End::Low);
             }
         }},
        {"on_labeled_test_high_type",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->type_end(End::High);
             }
         }},
        {"on_labeled_test_print",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->print_range();
             }
         }},
        {"on_labeled_test_to_pick",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->to_pick();
             }
         }},
        {"on_labeled_test_again",
         [](lv_event_t* e) {
             if (auto* self = test_of(e)) {
                 self->print_again();
             }
         }},
    });
}

void LabeledTestOverlay::before_show() {
    load_run();
    refresh_limit({});
    publish();
}

void LabeledTestOverlay::on_activate() {
    OverlayBase::on_activate();
    publish();
}

void LabeledTestOverlay::open() {
    error_text_.clear();
    to_setup();
    show(lv_screen_active());
}

// Setup

void LabeledTestOverlay::select_preset(int slot) {
    printer_.select_preset(slot);
    own_range_.reset();
    publish();
}

void LabeledTestOverlay::pick_lane(lv_obj_t* row) {
    pick_toolpath_lane(row, printer_.lanes(), printer_.lane(), nullptr,
                       [this](std::optional<int> slot) {
                           if (slot) {
                               printer_.select_lane(*slot);
                               own_range_.reset();
                               publish();
                           }
                       });
}

tuning::ValueRange LabeledTestOverlay::range() const {
    return own_range_ ? clamped(*own_range_) : default_range();
}

void LabeledTestOverlay::set_end(End end, double value) {
    auto ends = range();
    (end == End::Low ? ends.low : ends.high) = value;
    own_range_ = clamped(ends);
    publish();
}

void LabeledTestOverlay::step_end(End end, int steps) {
    const auto ends = range();
    set_end(end, stepped(end == End::Low ? ends.low : ends.high, steps));
}

void LabeledTestOverlay::type_end(End end) {
    const Typing takes = typing(end);
    ui_keypad_config_t config{};
    config.min_value = static_cast<float>(takes.min);
    config.max_value = static_cast<float>(takes.max);
    config.allow_decimal = takes.tenths;
    config.max_fraction_digits = takes.tenths ? 1 : 0;
    config.title_label = end == End::Low ? lv_tr("Lowest") : lv_tr("Highest");
    config.unit_label = takes.unit;
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [this, end, token = object_lifetime_.token()](float v) {
        if (!token.expired()) {
            set_end(end, static_cast<double>(v));
        }
    };
    ui_keypad_show(&config);
}

max_flow::Limit LabeledTestOverlay::flow_limit() const {
    return max_flow::limit_for(printer_.material(), printer_.catalog_id(),
                               std::max(0, printer_.machine_setup().tool));
}

tuning::GeneratedPrint LabeledTestOverlay::params(const tuning::MachineSetup& machine) const {
    PrinterState& state = get_printer_state();
    tuning::GeneratedPrint p;
    static_cast<tuning::MachineSetup&>(p) = machine;
    if (const auto area = tuning::print_area_of(state)) {
        p.area = *area;
    }
    p.nozzle_diameter_mm = printer_.nozzle_mm();
    p.filament_diameter_mm = state.get_discovery().filament_diameter_mm();
    const auto limit = flow_limit();
    p.max_flow_mm3_s = limit.known() ? static_cast<double>(limit.mm3_s) : kUnknownLimitMm3S;
    if (const auto* accel = get_toolpath_accel_limit()) {
        p.max_accel_mm_s2 = accel->own();
    }
    p.max_velocity_mm_s = lv_subject_get_int(state.motion_state().get_max_velocity_subject());
    return p;
}

tuning::GeneratedPrint LabeledTestOverlay::params() const {
    return params(printer_.machine_setup());
}

std::optional<tuning::PrintPlan> LabeledTestOverlay::plan(const tuning::MachineSetup& machine,
                                                          const std::vector<double>& values) const {
    return tuning::print_area_of(get_printer_state()) ? test_.plan(params(machine), values)
                                                      : std::nullopt;
}

std::string LabeledTestOverlay::no_plan_text() const {
    return lv_tr("The test does not fit this bed.");
}

std::string LabeledTestOverlay::refusal_text(ToolpathRefusal refusal,
                                             const tuning::MachineMacros& macros) const {
    switch (refusal) {
    case ToolpathRefusal::Ok:
    case ToolpathRefusal::NoToolpath: // the test is written for whatever nozzle is fitted
        break;
    case ToolpathRefusal::DoesNotFit:
        return no_plan_text();
    case ToolpathRefusal::Filament:
        return lv_tr("The test is made for 1.75 mm filament.");
    case ToolpathRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case ToolpathRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    case ToolpathRefusal::StartCommands:
        return test_print_start_refusal(macros);
    }
    return {};
}

// The print

void LabeledTestOverlay::print_range() {
    confirm(values_over(range()), true);
}

void LabeledTestOverlay::refresh_limit(std::function<void()> done) {
    ToolpathAccelLimit* accel = get_toolpath_accel_limit();
    if (!accel || printer_has_job(job_state())) {
        if (done) {
            done();
        }
        return;
    }
    accel->read(
        [this, accel, done, tok = lifetime_.token()](double own, double) {
            if (tok.expired()) {
                return;
            }
            if (!printer_has_job(job_state())) {
                accel->remember(own);
            }
            publish();
            if (done) {
                done();
            }
        },
        [this, done, tok = lifetime_.token()](const std::string& reason) {
            if (!tok.expired() && done) {
                set_error(reason);
            }
        });
}

bool LabeledTestOverlay::can_print(const std::vector<double>& values) {
    const auto machine = printer_.machine_setup();
    const auto refused = printer_.refusal(plan(machine, values).has_value(), true);
    if (printer_.preparing() || refused != ToolpathRefusal::Ok) {
        if (refused != ToolpathRefusal::Ok) {
            set_error(refusal_text(refused, machine.macros));
        }
        return false;
    }
    if (printer_.needs_filament()) {
        set_error(lv_tr("The test needs filament in the toolhead. Load it first."));
        return false;
    }
    return true;
}

void LabeledTestOverlay::confirm(const std::vector<double>& values, bool is_range) {
    if (!can_print(values)) {
        return;
    }
    refresh_limit([this, values, is_range, gen = ++confirm_gen_]() {
        if (gen != confirm_gen_) {
            return;
        }
        const auto machine = printer_.machine_setup();
        if ((is_range && values_over(range()) != values) || !plan(machine, values)) {
            set_error(range_changed_text());
        } else if (can_print(values)) {
            confirm_test_print(confirm_title(), confirm_message(), machine.macros,
                               object_lifetime_.token(), [this, values]() { begin_print(values); });
        }
    });
}

void LabeledTestOverlay::begin_print(const std::vector<double>& values) {
    error_text_.clear();
    const auto machine = printer_.machine_setup();
    const auto planned = plan(machine, values);
    if (printer_.refusal(planned.has_value(), true) != ToolpathRefusal::Ok) {
        if (!planned) {
            error_text_ = range_changed_text();
        }
        publish();
        return;
    }
    same_printer();
    print_.emplace();
    print_->run = Run{values, printer_.material(), printer_.catalog_id(), std::max(0, machine.tool),
                      !printer_.lane() && printer_.catalog_id().empty()};
    print_->partial = planned->partial;
    ToolpathPrinter::Request request;
    request.filename = test_.filename;
    request.no_file_text = range_changed_text();
    request.generate = [p = params(machine), values, plan = test_.plan, generate = test_.generate,
                        first_piece = test_.first_piece,
                        pieces_from = print_->pieces_from](const toolpath::PrintJob& job) mutable {
        static_cast<tuning::MachineSetup&>(p) = job.machine;
        p.max_accel_mm_s2 = job.max_accel_mm_s2;
        p.filament_tool = job.filament_tool;
        p.fan_percent = job.fan_percent;
        const auto print = plan(p, values);
        if (!print) {
            return std::string();
        }
        std::string gcode = generate(p, values);
        toolpath::tool_usage(job, print->filament_mm, 0.0, [&gcode](std::string_view line) {
            gcode += line;
            gcode += '\n';
        });
        const size_t first = std::min(gcode.find(first_piece), gcode.size());
        *pieces_from = static_cast<int>(100 * first / gcode.size()) + kProgressMargin;
        return gcode;
    };
    printer_.begin(request);
    publish();
}

void LabeledTestOverlay::on_start_failed(const std::string& reason) {
    same_printer();
    const bool stored = print_ && print_->started;
    print_.reset();
    if (stored) {
        store_run(); // the run before it waits again
    }
    set_error(reason);
}

bool LabeledTestOverlay::same_printer() {
    const std::string id = Config::get_instance()->get_active_printer_id();
    if (id == printer_id_) {
        return true;
    }
    printer_id_ = id;
    print_.reset();
    run_ = {};
    on_new_run();
    return false;
}

void LabeledTestOverlay::check_print() {
    if (!print_ || !print_->started || !same_printer()) {
        return;
    }
    // The last print's progress stands until the printer resets it for this one.
    const int progress =
        lv_subject_get_int(get_printer_state().print_state().get_print_progress_subject());
    print_->own_progress = print_->own_progress || progress < *print_->pieces_from;
    // RAW_PRINT_STATE_OK: the file is being read, a start macro's heat-up included.
    if (printer_.preparing() || job_state() != PrintJobState::PRINTING) {
        return;
    }
    if (print_->job_start <= 0.0) {
        const auto* history = get_print_history_manager();
        const auto* job = history ? newest_of(history->get_jobs(), test_.filename) : nullptr;
        if (job && job->status == PrintJobStatus::IN_PROGRESS) {
            print_->job_start = job->start_time;
            store_run();
        }
    }
    check_factors();
    if (print_->judgeable || print_->mislabeled || !print_->partial) {
        return;
    }
    // The duration runs through a start macro's purge and a filament change, in which the file does
    // not advance; the progress may still be the last print's when this one starts.
    auto& print = get_printer_state().print_state();
    if (lv_subject_get_int(print.get_print_duration_subject()) >= print_->partial->seconds &&
        lv_subject_get_int(print.get_print_progress_subject()) >= print_->partial->percent) {
        keep_print();
    }
}

void LabeledTestOverlay::check_factors() {
    // The file sets both factors to 100% before its first piece, so only what they are while the
    // pieces print counts.
    PrinterState& state = get_printer_state();
    const bool at_pieces = lv_subject_get_int(state.print_state().get_print_progress_subject()) >=
                           *print_->pieces_from;
    if (print_->mislabeled || !print_->own_progress || !at_pieces || full_factors()) {
        return;
    }
    spdlog::warn("{} The speed or flow factor changed during the print", test_.log_tag);
    print_->mislabeled = true;
    print_->judgeable = false;
    run_ = {};
    on_new_run();
    store_run();
    stage_ = Setup;
    publish();
}

void LabeledTestOverlay::keep_print() {
    run_ = print_->run;
    print_->judgeable = true;
    on_new_run();
    store_run();
    publish();
}

bool LabeledTestOverlay::has_pick() const {
    return !run_.values.empty() && (!print_ || !print_->started || print_->judgeable);
}

void LabeledTestOverlay::on_ended(PrintJobState state) {
    if (!same_printer() || !print_) {
        return;
    }
    if (state == PrintJobState::COMPLETE && !print_->judgeable && !print_->mislabeled) {
        keep_print();
    }
    // A canceled print may still answer. One that ended too soon has nothing to pick, and the run
    // before it is offered again only when no plastic was laid since.
    error_text_.clear();
    if (print_->judgeable) {
        stage_ = Pick;
    } else {
        error_text_ =
            print_->mislabeled
                ? std::string(lv_tr("The speed or flow was changed during the print, so its "
                                    "numbers are wrong. Print it again."))
                : cut_short_text();
        stage_ = Setup;
        auto& print = get_printer_state().print_state();
        if (lv_subject_get_int(print.get_print_duration_subject()) > 0) {
            run_ = {};
            on_new_run();
        }
    }
    print_.reset();
    store_run();
    publish();
    // Off the print's own call stack: the job's observer is what asked.
    object_lifetime_.defer("LabeledTestOverlay::return_from_print", [this]() {
        if (auto* print_status = lazy_global_if_exists<PrintStatusPanel>()) {
            lv_obj_t* page = print_status->get_panel();
            if (page && helix::nav::is_in_stack(page)) {
                helix::nav::close_overlay(page);
            }
        }
        object_lifetime_.defer("LabeledTestOverlay::raise", [this]() {
            if (get_root() && helix::nav::is_in_stack(get_root())) {
                raise_to_top();
            } else {
                show(lv_screen_active());
            }
        });
    });
}

// What was printed

void LabeledTestOverlay::load_run() {
    same_printer();
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || print_ || !run_.values.empty()) {
        return;
    }
    api->database_get_item(
        kDbNamespace, test_.db_key,
        object_lifetime_.bg_cb("LabeledTestOverlay::load_run",
                               [this](const nlohmann::json& doc) { take_stored(doc); }),
        [tag = test_.log_tag](const MoonrakerError& err) {
            spdlog::debug("{} Nothing stored: {}", tag, err.message);
        });
}

void LabeledTestOverlay::resume_print() {
    init_subjects();
    load_run();
}

void LabeledTestOverlay::take_stored(const nlohmann::json& doc) {
    const nlohmann::json* values = json_util::find_array(doc, test_.db_values);
    if (!values || print_ || !run_.values.empty()) {
        return;
    }
    Run run;
    for (const auto& v : *values) {
        if (v.is_number() && test_.plausible(v.get<double>())) {
            run.values.push_back(v.get<double>());
        }
    }
    run.material = json_util::safe_string(doc, "material");
    run.catalog_id = json_util::safe_string(doc, "catalog_id");
    run.head = std::max(0, json_util::safe_int(doc, "head"));
    run.from_button = json_util::safe_bool(doc, "from_button");
    const bool rising = std::adjacent_find(run.values.begin(), run.values.end(),
                                           std::greater_equal<>()) == run.values.end();
    if (run.material.empty() || !rising || run.values.size() < test_.min_values ||
        run.values.size() > test_.max_values) {
        return;
    }
    const nlohmann::json* printing = json_util::find_object(doc, "printing");
    if (!printing) {
        run_ = std::move(run);
        on_new_run();
        publish();
        return;
    }
    Print print;
    print.run = std::move(run);
    print.started = true;
    print.own_progress = true;
    print.job_start = json_util::safe_double(*printing, "job_start");
    *print.pieces_from = std::clamp(json_util::safe_int(*printing, "pieces_from"), 1, 100);
    print.judgeable = json_util::safe_bool(*printing, "judgeable");
    if (const auto* partial = json_util::find_object(*printing, "partial")) {
        print.partial = tuning::PrintPlan::Partial{json_util::safe_int(*partial, "seconds"),
                                                   json_util::safe_int(*partial, "percent")};
    }
    if (printer_has_job(job_state()) && prints_file(test_.filename)) {
        follow(std::move(print));
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->history().get_history_list(
        kHistoryJobs, 0, 0.0, 0.0,
        [this, print, tok = object_lifetime_.token()](const std::vector<PrintHistoryJob>& jobs,
                                                      uint64_t) {
            tok.defer("LabeledTestOverlay::settle", [this, print, jobs]() { settle(print, jobs); });
        },
        [tag = test_.log_tag](const MoonrakerError& err) {
            spdlog::warn("{} No history to look the print up in: {}", tag, err.message);
        });
}

void LabeledTestOverlay::follow(Print print) {
    spdlog::info("{} Following the print again", test_.log_tag);
    print_ = std::move(print);
    if (print_->judgeable) {
        run_ = print_->run;
        on_new_run();
    }
    printer_.resume(test_.filename);
    check_print();
    publish();
}

void LabeledTestOverlay::settle(const Print& print, const std::vector<PrintHistoryJob>& jobs) {
    if (print_ || !run_.values.empty()) {
        return;
    }
    const auto* job = newest_of(jobs, test_.filename);
    if (job && job->status == PrintJobStatus::IN_PROGRESS) {
        follow(print);
        return;
    }
    // Another job of the same name made another part.
    const bool this_one =
        job && print.job_start > 0.0 && std::fabs(job->start_time - print.job_start) < 1.0;
    // The print leaves both factors as they were last, so one that is off was changed during it.
    const bool labeled = !prints_file(test_.filename) || full_factors();
    if (this_one && labeled && (print.judgeable || job->status == PrintJobStatus::COMPLETED)) {
        run_ = print.run;
        on_new_run();
    } else {
        spdlog::info("{} The last print cannot be judged, so it is not offered", test_.log_tag);
    }
    store_run();
    publish();
}

void LabeledTestOverlay::store_run() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    const auto failed = [tag = test_.log_tag](const MoonrakerError& err) {
        spdlog::warn("{} Could not store the test: {}", tag, err.message);
    };
    const bool printing = print_ && print_->started && !print_->mislabeled;
    const Run& run = printing ? print_->run : run_;
    if (run.values.empty()) {
        api->database_delete_item(kDbNamespace, test_.db_key, []() {}, failed);
        return;
    }
    nlohmann::json doc = {{test_.db_values, run.values},
                          {"material", run.material},
                          {"catalog_id", run.catalog_id},
                          {"head", run.head},
                          {"from_button", run.from_button}};
    if (printing) {
        nlohmann::json job = {{"job_start", print_->job_start},
                              {"pieces_from", print_->pieces_from->load()},
                              {"judgeable", print_->judgeable}};
        if (print_->partial) {
            job["partial"] = {{"seconds", print_->partial->seconds},
                              {"percent", print_->partial->percent}};
        }
        doc["printing"] = std::move(job);
    }
    api->database_post_item(kDbNamespace, test_.db_key, doc, []() {}, failed);
}

void resume_labeled_print(IMoonrakerAPI& api, const char* db_key,
                          std::function<LabeledTestOverlay&()> overlay) {
    api.database_get_item(
        kDbNamespace, db_key,
        [overlay = std::move(overlay)](const nlohmann::json& doc) {
            if (json_util::find_object(doc, "printing")) {
                queue_update("resume_labeled_print", [overlay]() { overlay().resume_print(); });
            }
        },
        [db_key](const MoonrakerError& err) {
            spdlog::debug("[LabeledTest] No {} stored: {}", db_key, err.message);
        });
}

// The pick

void LabeledTestOverlay::to_setup() {
    stage_ = Setup;
    publish();
}

void LabeledTestOverlay::to_pick() {
    if (has_pick()) {
        error_text_.clear();
        stage_ = Pick;
        publish();
    }
}

void LabeledTestOverlay::close_on_setup() {
    own_range_.reset();
    stage_ = Setup;
    if (get_root()) {
        helix::nav::close_overlay(get_root());
    }
}

// Publishing

void LabeledTestOverlay::set_error(const std::string& reason) {
    error_text_ = reason;
    publish();
}

void LabeledTestOverlay::publish_if_visible() {
    if (is_visible()) {
        publish();
    }
}

void LabeledTestOverlay::publish() {
    if (!subjects_initialized_) {
        return;
    }
    const auto machine = printer_.machine_setup();
    const auto ends = range();
    const auto planned = plan(machine, values_over(ends));
    const auto refused = printer_.refusal(planned.has_value(), true);
    const bool busy = printer_.preparing();
    // Why it cannot print now outranks why the last try failed.
    const std::string message =
        busy ? std::string()
             : (refused != ToolpathRefusal::Ok ? refusal_text(refused, machine.macros)
                                               : error_text_);
    lv_subject_set_string(&message_, message.c_str());
    lv_subject_set_int(&has_error_, message.empty() ? 0 : 1);
    lv_subject_set_int(&refusal_, static_cast<int>(refused));
    lv_subject_set_int(&busy_, busy ? 1 : 0);
    lv_subject_set_string(&primary_, busy ? lv_tr("Preparing the print") : lv_tr("Print the test"));

    lv_subject_set_int(&preset_, printer_.preset());
    const auto lane = printer_.lane();
    if (lane) {
        lv_subject_set_string(&lane_text_, FilamentMapper::format_slot_label(*lane).c_str());
        lv_subject_set_int(&lane_color_, static_cast<int>(lane->color_rgb));
    }
    lv_subject_set_int(&has_lanes_, lane ? 1 : 0);

    lv_subject_set_string(&low_, value_label(ends.low).c_str());
    lv_subject_set_string(&high_, value_label(ends.high).c_str());
    lv_subject_set_string(&source_, own_range_ ? lv_tr("Your own range") : source_text().c_str());
    std::string time;
    std::string filament;
    if (planned) {
        time = fmt::format(fmt::runtime(lv_tr("about {} min")), (planned->seconds + 59) / 60);
        const float grams = filament::file_weight_g(0.0, planned->filament_mm, printer_.material());
        filament = grams > 0.0f ? fmt::format("{:.0f} g", grams) : std::string();
    }
    lv_subject_set_string(&time_, time.c_str());
    lv_subject_set_string(&filament_, filament.c_str());
    lv_subject_set_int(&has_run_, has_pick() ? 1 : 0);
    publish_test();
    lv_subject_set_int(&stage_subject_, stage_);
}

} // namespace helix::ui
