// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_labeled_test_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_nav.h"
#include "ui_panel_print_status.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "connection_state.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "filament_database.h"
#include "json_utils.h"
#include "moonraker_history_api.h"
#include "nozzle_size.h"
#include "pa_tower_start.h"
#include "print_area.h"
#include "print_job_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "translation_loader.h"
#include "tune_controller.h"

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
/// Two readings of one job's start time differ by less, in seconds.
constexpr double kSameStartS = 1.0;
/// How far a labeled piece's place in the file and the reported progress may differ.
constexpr int kProgressMargin = 2;
constexpr int kFullFactor = 100;
/// The printer reports a pressure advance it has set within this, in ms.
constexpr uint32_t kReportedWithinMs = 3000;

/// RAW_PRINT_STATE_OK: the printer's own job, whoever started it.
PrintJobState job_state() {
    return get_printer_state().print_state().get_print_job_state();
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
      printer_(get_printer_state(), {[this]() { start_seen_ = true; },
                                     [this]() { on_printing(); },
                                     [this](const std::string& reason) { on_start_failed(reason); },
                                     {}}) {}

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
    // RAW_PRINT_STATE_OK: the printer's own job, whoever started it.
    job_observer_ = observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](LabeledTestOverlay* self, PrintJobState s) { self->on_job_state(s); },
        state.get_subjects_lifetime());
    connection_observer_ = observe<int>(
        state.network_state().get_printer_connection_state_subject(), this,
        [](LabeledTestOverlay* self, int s) { self->on_connection(s); },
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
    job_observer_.reset();
    connection_observer_.reset();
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
    settle();
    refresh_limit({});
    publish();
}

void LabeledTestOverlay::on_activate() {
    OverlayBase::on_activate();
    publish();
}

void LabeledTestOverlay::open() {
    if (!live_) {
        error_text_.clear(); // else why the running print will not be offered
    }
    printer_.forget_filament_picks();
    own_range_.reset();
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
    config.allow_decimal = takes.decimals > 0;
    config.max_fraction_digits = takes.decimals;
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
    complete(p);
    if (const auto own = own_while_putting_back(p.heater); own && p.pressure_advance) {
        p.pressure_advance = own;
    }
    return p;
}

bool LabeledTestOverlay::run_is_this_hotend() const {
    return run_.head == std::max(0, printer_.machine_setup().tool) &&
           std::fabs((run_.nozzle_mm > 0.0 ? run_.nozzle_mm : nozzle_size::kDefaultNozzleMm) -
                     params().nozzle_diameter_mm) < 0.01;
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
    case ToolpathRefusal::NoPreset:
        return lv_tr("No button matches the loaded filament. Pick one.");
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
    const auto refused = printer_.refusal(plan(machine, values).has_value(), true, true);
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
    if (printer_.refusal(planned.has_value(), true, true) != ToolpathRefusal::Ok) {
        if (!planned) {
            error_text_ = range_changed_text();
        }
        publish();
        return;
    }
    same_printer();
    next_ = Record{};
    next_->run = Run{values, printer_.material(), printer_.catalog_id(), std::max(0, machine.tool),
                     !printer_.lane() && printer_.catalog_id().empty()};
    next_->run.extruder = machine.heater;
    next_->run.own_pressure_advance = params(machine).pressure_advance;
    next_->run.nozzle_mm =
        nozzle_size::nozzle_on_extruder(get_printer_state(), machine.heater).value_or(0.0);
    const auto& ams = AmsState::instance();
    if (const auto from = printer_.lane()) {
        next_->run.slot = from->slot_index;
    } else if (const auto feeding = ams.lane_feeding_tool(machine.tool)) {
        next_->run.slot = feeding->slot;
    }
    const auto spool = next_->run.slot >= 0
                           ? std::optional(ams.get_backend()->get_slot_info(next_->run.slot))
                           : ams.get_external_spool_info();
    next_->run.spool_id = spool ? std::max(0, spool->spoolman_id) : 0;
    if (planned->first_piece_seconds) {
        next_->partial = Record::Partial{*planned->first_piece_seconds, 100};
    }
    start_seen_ = false;
    ToolpathPrinter::Request request;
    request.filename = test_.filename;
    request.no_file_text = range_changed_text();
    request.generate = [p = params(machine), values, plan = test_.plan, generate = test_.generate,
                        piece = std::string(test_.piece), this,
                        tok = object_lifetime_.token()](const toolpath::PrintJob& job) mutable {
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
        const auto percent = [size = gcode.size()](size_t at) {
            return static_cast<int>(100 * std::min(at, size) / size);
        };
        tok.defer("LabeledTestOverlay::pieces",
                  [this, from = percent(gcode.find(piece + "1/")) + kProgressMargin,
                   second = percent(gcode.find(piece + "2/")) + kProgressMargin,
                   to = percent(gcode.rfind(tuning::kPiecesEnd)) - kProgressMargin]() {
                      if (next_) {
                          next_->pieces_from = from;
                          next_->pieces_to = to;
                          if (next_->partial) {
                              next_->partial->percent = second;
                          }
                      }
                  });
        return gcode;
    };
    printer_.begin(request);
    publish();
}

void LabeledTestOverlay::on_start_failed(const std::string& reason) {
    same_printer();
    next_.reset();
    set_error(reason);
}

bool LabeledTestOverlay::same_printer() {
    const std::string id = Config::get_instance()->get_active_printer_id();
    if (id == printer_id_) {
        return true;
    }
    printer_id_ = id;
    record_.reset();
    next_.reset();
    putting_back_.reset();
    live_ = false;
    ++settle_gen_;
    offer();
    return false;
}

void LabeledTestOverlay::on_printing() {
    if (same_printer() && next_) {
        // After a break in the connection the job may be another one of the same name. The part
        // before it is gone either way.
        live_ = start_seen_;
        next_->spoiled = !live_;
        record_ = live_ || next_->run.own_pressure_advance ? std::move(next_) : std::nullopt;
        next_.reset();
        ++settle_gen_;
        store();
        offer();
        check_print();
    }
    publish();
}

void LabeledTestOverlay::on_connection(int state) {
    if (state != static_cast<int>(ConnectionState::CONNECTED)) {
        live_ = false;
        start_seen_ = false;
        ++settle_gen_;
    }
}

void LabeledTestOverlay::on_job_state(PrintJobState state) {
    if (printer_has_job(state)) {
        return;
    }
    if (same_printer() && live_) {
        finish(state == PrintJobState::COMPLETE);
    } else {
        settle();
    }
}

void LabeledTestOverlay::check_print() {
    // RAW_PRINT_STATE_OK: the file is being read, a start macro's heat-up included.
    if (!same_printer() || !live_ || !record_ || job_state() != PrintJobState::PRINTING) {
        return;
    }
    if (record_->run.job_start <= 0.0) {
        look_up_job();
    }
    auto& print = get_printer_state().print_state();
    const int progress = lv_subject_get_int(print.get_print_progress_subject());
    // The file sets both factors to 100% before its first piece, and an end macro may set its own.
    if (record_->spoiled) {
        return;
    }
    if (progress >= record_->pieces_from && progress < record_->pieces_to && !full_factors()) {
        spdlog::warn("{} The speed or flow factor changed during the print", test_.log_tag);
        error_text_ = lv_tr("The speed or flow was changed during the print, so its numbers are "
                            "wrong. Print it again.");
        record_->spoiled = true;
        record_->judgeable = false;
    } else if (!record_->judgeable && record_->partial &&
               // The duration runs through a start macro's purge and a filament change, in which
               // the file does not advance.
               lv_subject_get_int(print.get_print_duration_subject()) >=
                   record_->partial->seconds &&
               progress >= record_->partial->percent) {
        record_->judgeable = true;
    } else {
        return;
    }
    store();
    offer();
    publish();
}

void LabeledTestOverlay::finish(bool completed) {
    live_ = false;
    ++settle_gen_;
    if (record_) {
        if (!completed) {
            put_back_pressure_advance();
        }
        // A canceled print may still answer, by the pieces it laid.
        record_->judgeable = !record_->spoiled && (record_->judgeable || completed);
        if (!record_->spoiled) {
            error_text_ = record_->judgeable ? std::string() : cut_short_text();
        }
        if (!record_->judgeable) {
            record_.reset();
        }
        store();
    }
    offer();
    stage_ = record_ ? Pick : Setup;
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

void LabeledTestOverlay::on_printer_ready() {
    init_subjects();
    settle();
}

void LabeledTestOverlay::settle() {
    same_printer();
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || live_) {
        return; // what this app sees of the job is newer than anything stored
    }
    if (putting_back_ && putting_back_->failed && !printer_has_job(job_state())) {
        send_put_back();
    }
    const auto take = [this, gen = ++settle_gen_](std::optional<Record> stored) {
        if (gen == settle_gen_ && same_printer()) {
            record_ = std::move(stored);
            if (record_) {
                look_up_job();
            } else {
                offer();
                publish();
            }
        }
    };
    api->database_get_item(
        kDbNamespace, test_.db_key,
        object_lifetime_.bg_cb("LabeledTestOverlay::settle",
                               [this, take](const nlohmann::json& doc) { take(parse(doc)); }),
        object_lifetime_.bg_cb("LabeledTestOverlay::settle_failed", [this, take](
                                                                        const MoonrakerError& err) {
            if (err.is_not_found()) {
                take(std::nullopt);
            } else {
                spdlog::warn("{} Could not read the last print: {}", test_.log_tag, err.message);
            }
        }));
}

void LabeledTestOverlay::look_up_job() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    const auto answered = [this, gen = settle_gen_](const std::vector<PrintHistoryJob>& jobs) {
        if (gen == settle_gen_ && same_printer() && record_) {
            judge(jobs);
            offer();
            publish();
        }
    };
    // The job that runs is the newest of all.
    api->history().get_history_list(
        live_ ? 1 : kHistoryJobs, 0, 0.0, 0.0,
        object_lifetime_.bg_cb(
            "LabeledTestOverlay::jobs",
            [answered](const std::vector<PrintHistoryJob>& jobs, uint64_t) { answered(jobs); }),
        // Without a history the record alone counts: judgeable by what an app saw of the job.
        object_lifetime_.bg_cb(
            "LabeledTestOverlay::no_jobs", [this, answered](const MoonrakerError& err) {
                spdlog::debug("{} No job history: {}", test_.log_tag, err.message);
                answered({});
            }));
}

void LabeledTestOverlay::put_back_pressure_advance() {
    Run& run = record_->run;
    if (const auto own = std::exchange(run.own_pressure_advance, std::nullopt)) {
        putting_back_ = PutBack{run.extruder, *own, run.values};
        send_put_back();
    }
}

void LabeledTestOverlay::send_put_back() {
    const auto own = own_while_putting_back(putting_back_->extruder);
    if (!own) {
        putting_back_.reset();
        return;
    }
    spdlog::info("{} Putting pressure advance back to {:.4f}", test_.log_tag, *own);
    putting_back_->failed = false;
    putting_back_->done_at.reset();
    tune::set_pressure_advance(
        get_moonraker_api(), putting_back_->extruder, static_cast<float>(*own),
        object_lifetime_.bg_cb("LabeledTestOverlay::put_back", [this](tune::SendResult result) {
            if (putting_back_ && result == tune::SendResult::Failed) {
                putting_back_->failed = true;
            } else if (putting_back_ && result == tune::SendResult::Done) {
                putting_back_->done_at = lv_tick_get();
            }
        }));
}

std::optional<double> LabeledTestOverlay::owns_pressure_advance(const std::string& extruder,
                                                                double k) {
    std::optional<double> before;
    if (record_ && record_->run.extruder == extruder && record_->run.own_pressure_advance) {
        before = std::exchange(record_->run.own_pressure_advance, k);
        store();
    }
    if (putting_back_ && putting_back_->extruder == extruder) {
        before = std::exchange(putting_back_->own, k);
    }
    return before;
}

std::optional<double>
LabeledTestOverlay::own_while_putting_back(const std::string& extruder) const {
    if (!putting_back_ || putting_back_->extruder != extruder ||
        (putting_back_->done_at && lv_tick_elaps(*putting_back_->done_at) > kReportedWithinMs)) {
        return std::nullopt;
    }
    const auto now = get_printer_state().temperature_state().extruder_pressure_advance(extruder);
    const auto same = [now](double k) { return std::fabs(k - static_cast<double>(*now)) < 5e-5; };
    // Any other value is one somebody has set since.
    return now && !same(putting_back_->own) &&
                   std::any_of(putting_back_->values.begin(), putting_back_->values.end(), same)
               ? std::optional(putting_back_->own)
               : std::nullopt;
}

void LabeledTestOverlay::judge(const std::vector<PrintHistoryJob>& jobs) {
    const auto* job = newest_of(jobs, test_.filename);
    const bool running = printer_has_job(job_state());
    double& start = record_->run.job_start;
    if (record_->spoiled && !live_ && !running) {
        const bool newer = job && start > 0.0 && job->start_time >= start + kSameStartS;
        if (!newer && !(job && job->status == PrintJobStatus::COMPLETED)) {
            put_back_pressure_advance();
        }
        record_.reset();
        store();
        return;
    }
    if (!job) {
        return;
    }
    const bool in_progress = job->status == PrintJobStatus::IN_PROGRESS;
    if (live_) {
        if (start <= 0.0 && in_progress && running) {
            start = job->start_time;
            store();
        }
        return;
    }
    // Its file never reached the line that puts the pressure advance back.
    const bool ended_early = !running && job->status != PrintJobStatus::COMPLETED;
    if (start <= 0.0) {
        if (ended_early && record_->run.own_pressure_advance) {
            put_back_pressure_advance();
            store();
        }
        return;
    }
    if (std::fabs(job->start_time - start) < kSameStartS) {
        if (in_progress && running) {
            spdlog::info("{} Following the print again", test_.log_tag);
            live_ = true;
            printer_.resume(test_.filename);
            check_print();
        } else if (job->status == PrintJobStatus::COMPLETED && !record_->judgeable) {
            record_->judgeable = true;
            store();
        } else if (ended_early && !in_progress && record_->run.own_pressure_advance) {
            put_back_pressure_advance();
            store();
        }
    } else if (job->start_time > start) {
        spdlog::info("{} A newer part was printed over the last one", test_.log_tag);
        if (ended_early) {
            put_back_pressure_advance();
        }
        record_.reset();
        if (!running) {
            store(); // while it runs, the app that started it may be storing its record
        }
    }
}

void LabeledTestOverlay::offer() {
    const Run offered = record_ && record_->judgeable ? record_->run : Run{};
    const bool same = offered.job_start == run_.job_start && offered.values == run_.values;
    run_ = offered;
    if (!same) {
        on_new_run();
    }
    if (run_.values.empty()) {
        stage_ = Setup;
    }
}

std::optional<LabeledTestOverlay::Record>
LabeledTestOverlay::parse(const nlohmann::json& doc) const {
    Record record;
    Run& run = record.run;
    if (const auto* values = json_util::find_array(doc, test_.db_values)) {
        for (const auto& v : *values) {
            if (v.is_number() && test_.plausible(v.get<double>())) {
                run.values.push_back(v.get<double>());
            }
        }
    }
    run.material = json_util::safe_string(doc, "material");
    const bool rising = std::adjacent_find(run.values.begin(), run.values.end(),
                                           std::greater_equal<>()) == run.values.end();
    if (run.material.empty() || !rising || run.values.size() < test_.min_values ||
        run.values.size() > test_.max_values) {
        return std::nullopt;
    }
    run.catalog_id = json_util::safe_string(doc, "catalog_id");
    run.head = std::max(0, json_util::safe_int(doc, "head"));
    run.from_button = json_util::safe_bool(doc, "from_button");
    run.job_start = json_util::safe_double(doc, "job_start");
    run.extruder = json_util::safe_string(doc, "extruder");
    if (const double own = json_util::safe_double(doc, "own_pressure_advance", -1.0); own >= 0.0) {
        run.own_pressure_advance = own;
    }
    run.nozzle_mm = json_util::safe_double(doc, "nozzle_mm");
    run.slot = json_util::safe_int(doc, "slot", -1);
    run.spool_id = json_util::safe_int(doc, "spool_id");
    record.spoiled = json_util::safe_bool(doc, "spoiled");
    record.judgeable = json_util::safe_bool(doc, "judgeable");
    record.pieces_from = json_util::safe_int(doc, "pieces_from");
    record.pieces_to = json_util::safe_int(doc, "pieces_to", 100);
    if (const auto* partial = json_util::find_object(doc, "partial")) {
        record.partial = Record::Partial{json_util::safe_int(*partial, "seconds"),
                                         json_util::safe_int(*partial, "percent")};
    }
    return record;
}

void LabeledTestOverlay::store() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    const auto failed = [tag = test_.log_tag](const MoonrakerError& err) {
        spdlog::warn("{} Could not store the test: {}", tag, err.message);
    };
    if (!record_) {
        api->database_delete_item(kDbNamespace, test_.db_key, []() {}, failed);
        return;
    }
    const Run& run = record_->run;
    nlohmann::json doc = {{test_.db_values, run.values},
                          {"material", run.material},
                          {"catalog_id", run.catalog_id},
                          {"head", run.head},
                          {"from_button", run.from_button},
                          {"job_start", run.job_start},
                          {"nozzle_mm", run.nozzle_mm},
                          {"judgeable", record_->judgeable},
                          {"slot", run.slot},
                          {"spool_id", run.spool_id},
                          {"spoiled", record_->spoiled},
                          {"pieces_from", record_->pieces_from},
                          {"pieces_to", record_->pieces_to}};
    if (!run.extruder.empty()) {
        doc["extruder"] = run.extruder;
    }
    if (run.own_pressure_advance) {
        doc["own_pressure_advance"] = *run.own_pressure_advance;
    }
    if (record_->partial) {
        doc["partial"] = {{"seconds", record_->partial->seconds},
                          {"percent", record_->partial->percent}};
    }
    api->database_post_item(kDbNamespace, test_.db_key, doc, []() {}, failed);
}

void resume_labeled_print(IMoonrakerAPI& api, const char* db_key, LabeledTestOverlay* existing,
                          std::function<LabeledTestOverlay&()> make) {
    if (existing) {
        existing->on_printer_ready();
        return;
    }
    api.database_get_item(
        kDbNamespace, db_key,
        [make = std::move(make)](const nlohmann::json& doc) {
            if (!doc.is_object()) {
                return;
            }
            queue_update("resume_labeled_print",
                         [make, judgeable = json_util::safe_bool(doc, "judgeable")]() {
                             if (!judgeable || printer_has_job(job_state())) {
                                 make().on_printer_ready();
                             }
                         });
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
    if (!run_.values.empty()) {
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
    const auto refused = printer_.refusal(planned.has_value(), true, true);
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
    lv_subject_set_int(&has_run_, run_.values.empty() ? 0 : 1);
    publish_test();
    lv_subject_set_int(&stage_subject_, stage_);
}

} // namespace helix::ui
