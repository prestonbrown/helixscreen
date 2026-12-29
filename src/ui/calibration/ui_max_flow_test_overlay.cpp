// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_max_flow_test_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_nav.h"
#include "ui_panel_print_status.h"
#include "ui_toast_manager.h"

#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "filament_database.h"
#include "json_utils.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "pa_tower_start.h"
#include "print_area.h"
#include "print_job_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kDbNamespace = "helix-screen";
constexpr const char* kDbKey = "max_flow_test";
/// Where a material nobody states a limit for starts.
constexpr double kUnknownStartMm3S = 8.0;
/// The labels and the prime line print no faster than this.
constexpr double kSafeFlowMm3S = 8.0;

std::string refusal_message(ToolpathRefusal refusal, const tuning::MachineMacros& macros) {
    switch (refusal) {
    case ToolpathRefusal::Ok:
    case ToolpathRefusal::NoToolpath: // the test is written for whatever nozzle is fitted
        break;
    case ToolpathRefusal::DoesNotFit:
        return lv_tr("The test does not fit this bed.");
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

std::string source_text(max_flow::Source source) {
    switch (source) {
    case max_flow::Source::User:
        return lv_tr("Your saved limit");
    case max_flow::Source::Product:
    case max_flow::Source::Type:
    case max_flow::Source::Family:
        return lv_tr("OrcaSlicer's limit for this material");
    case max_flow::Source::Hotend:
        return lv_tr("Your toolhead's limit");
    case max_flow::Source::None:
        break;
    }
    return lv_tr("A careful guess: no limit is known");
}

} // namespace

MaxFlowTestOverlay& get_max_flow_test_overlay() {
    return lazy_global<MaxFlowTestOverlay>("MaxFlowTestOverlay");
}

MaxFlowTestOverlay::MaxFlowTestOverlay()
    : printer_(get_printer_state(), {{},
                                     [this]() {
                                         // Printing: the plate now holds these patches, whatever
                                         // becomes of the job.
                                         run_ = pending_;
                                         picked_ = -1;
                                         store_run();
                                         publish();
                                     },
                                     [this](const std::string& reason) { set_error(reason); },
                                     [this](PrintJobState) { on_ended(); }}) {}

void MaxFlowTestOverlay::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_subject_, 0, "flow_test_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(busy_, 0, "flow_test_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "flow_test_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(has_error_, 0, "flow_test_has_error", subjects_);
    UI_MANAGED_SUBJECT_INT(preset_, 0, "flow_test_preset", subjects_);
    UI_MANAGED_SUBJECT_INT(has_lanes_, 0, "flow_test_has_lanes", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_color_, 0, "flow_test_lane_color", subjects_);
    UI_MANAGED_SUBJECT_INT(has_run_, 0, "flow_test_has_run", subjects_);
    UI_MANAGED_SUBJECT_INT(picked_subject_, -1, "flow_test_picked", subjects_);
    UI_MANAGED_SUBJECT_INT(count_, 0, "flow_test_count", subjects_);
    UI_MANAGED_SUBJECT_INT(no_fine_, 1, "flow_test_no_fine", subjects_);
    UI_MANAGED_SUBJECT_STRING(lane_text_, lane_buf_, "", "flow_test_lane_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(message_, message_buf_, "", "flow_test_message", subjects_);
    UI_MANAGED_SUBJECT_STRING(start_, start_buf_, "", "flow_test_start", subjects_);
    UI_MANAGED_SUBJECT_STRING(source_, source_buf_, "", "flow_test_source", subjects_);
    UI_MANAGED_SUBJECT_STRING(range_, range_buf_, "", "flow_test_range", subjects_);
    UI_MANAGED_SUBJECT_STRING(time_, time_buf_, "", "flow_test_time", subjects_);
    UI_MANAGED_SUBJECT_STRING(filament_, filament_buf_, "", "flow_test_filament", subjects_);
    UI_MANAGED_SUBJECT_STRING(primary_, primary_buf_, "", "flow_test_primary", subjects_);
    UI_MANAGED_SUBJECT_STRING(save_text_, save_buf_, "", "flow_test_save_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(note_, note_buf_, "", "flow_test_note", subjects_);
    for (int i = 0; i < flow_test::kPatches; ++i) {
        const std::string name = "flow_test_patch_" + std::to_string(i);
        UI_MANAGED_SUBJECT_STRING_N(patch_[static_cast<size_t>(i)], patch_buf_[i],
                                    sizeof(patch_buf_[i]), "", name.c_str(), subjects_);
    }
    subjects_initialized_ = true;

    AmsState& ams = AmsState::instance();
    lanes_observer_ = observe<int>(
        ams.get_slots_version_subject(), this,
        [](MaxFlowTestOverlay* self, int) { self->publish_if_visible(); },
        ams.get_subjects_lifetime());
    PrinterState& state = get_printer_state();
    lifecycle_observer_ = observe_print_lifecycle(
        state.print_state().get_print_lifecycle_subject(), this,
        [](MaxFlowTestOverlay* self, PrintState) { self->publish_if_visible(); },
        state.get_subjects_lifetime());

    // Runs from StaticSubjectRegistry::deinit_all(), which may come after
    // StaticPanelRegistry has destroyed the overlay.
    StaticSubjectRegistry::instance().register_deinit("MaxFlowTestOverlay", []() {
        if (auto* self = lazy_global_if_exists<MaxFlowTestOverlay>()) {
            self->lanes_observer_.reset();
            self->lifecycle_observer_.reset();
            self->subjects_.deinit_all();
            self->subjects_initialized_ = false;
        }
    });
}

void MaxFlowTestOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_flow_test_preset",
         [](lv_event_t* e) {
             get_max_flow_test_overlay().select_preset(event_user_int(e).value_or(0));
         }},
        {"on_flow_test_lane",
         [](lv_event_t* e) {
             get_max_flow_test_overlay().pick_lane(lv_event_get_current_target_obj(e));
         }},
        {"on_flow_test_step",
         [](lv_event_t* e) {
             get_max_flow_test_overlay().step_start(event_user_int(e).value_or(0));
         }},
        {"on_flow_test_type", [](lv_event_t*) { get_max_flow_test_overlay().type_start(); }},
        {"on_flow_test_print", [](lv_event_t*) { get_max_flow_test_overlay().print_wide(); }},
        {"on_flow_test_to_pick", [](lv_event_t*) { get_max_flow_test_overlay().to_pick(); }},
        {"on_flow_test_to_setup", [](lv_event_t*) { get_max_flow_test_overlay().to_setup(); }},
        {"on_flow_test_patch",
         [](lv_event_t* e) { get_max_flow_test_overlay().pick(event_user_int(e).value_or(-1)); }},
        {"on_flow_test_fine", [](lv_event_t*) { get_max_flow_test_overlay().print_fine(); }},
        {"on_flow_test_save", [](lv_event_t*) { get_max_flow_test_overlay().save(); }},
    });
}

void MaxFlowTestOverlay::before_show() {
    error_text_.clear();
    load_run();
    publish();
}

void MaxFlowTestOverlay::on_activate() {
    OverlayBase::on_activate();
    publish();
}

// Setup

void MaxFlowTestOverlay::select_preset(int slot) {
    printer_.select_preset(slot);
    start_mm3_s_ = 0.0;
    publish();
}

void MaxFlowTestOverlay::pick_lane(lv_obj_t* row) {
    pick_toolpath_lane(row, printer_.lanes(), printer_.lane(), nullptr,
                       [this](std::optional<int> slot) {
                           if (slot) {
                               printer_.select_lane(*slot);
                               start_mm3_s_ = 0.0;
                               publish();
                           }
                       });
}

double MaxFlowTestOverlay::start_flow() const {
    if (start_mm3_s_ > 0.0) {
        return start_mm3_s_;
    }
    const int head = std::max(0, printer_.machine_setup().tool);
    const auto limit = max_flow::limit_for(printer_.material(), printer_.catalog_id(), head);
    return limit.known() ? static_cast<double>(limit.mm3_s) : kUnknownStartMm3S;
}

void MaxFlowTestOverlay::set_start(double mm3_s) {
    start_mm3_s_ = std::clamp(mm3_s, 1.0, static_cast<double>(max_flow::kMaxSettableMm3S) / 2.0);
    publish();
}

void MaxFlowTestOverlay::step_start(int steps) {
    const double now = start_flow();
    set_start(now + steps * (now + std::min(steps, 0) < 10.0 ? 0.5 : 1.0));
}

void MaxFlowTestOverlay::type_start() {
    ui_keypad_config_t config{};
    config.min_value = 1.0f;
    config.max_value = max_flow::kMaxSettableMm3S / 2.0f;
    config.allow_decimal = true;
    config.max_fraction_digits = 1;
    config.title_label = lv_tr("Start value");
    config.unit_label = "mm³/s";
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [this, token = object_lifetime_.token()](float v) {
        if (!token.expired()) {
            set_start(static_cast<double>(v));
        }
    };
    ui_keypad_show(&config);
}

flow_test::PrintParams MaxFlowTestOverlay::params(const tuning::MachineSetup& machine,
                                                  const tuning::PrintArea& area) const {
    flow_test::PrintParams p;
    static_cast<tuning::MachineSetup&>(p) = machine;
    p.area = area;
    p.nozzle_diameter_mm = printer_.nozzle_mm();
    p.filament_diameter_mm = get_printer_state().get_discovery().filament_diameter_mm();
    return p;
}

ToolpathRefusal MaxFlowTestOverlay::refusal() const {
    const auto area = tuning::print_area_of(get_printer_state());
    const auto flows = flow_test::wide_flows(start_flow(), max_flow::kMaxSettableMm3S);
    return printer_.refusal(
        area && flow_test::layout(params(printer_.machine_setup(), *area), flows), true);
}

// The print

void MaxFlowTestOverlay::print_wide() {
    confirm(flow_test::wide_flows(start_flow(), max_flow::kMaxSettableMm3S));
}

std::vector<double> MaxFlowTestOverlay::next_flows() const {
    const auto next = static_cast<size_t>(picked_ + 1);
    return picked_ >= 0 && next < run_.flows.size()
               ? flow_test::fine_flows(run_.flows[next - 1], run_.flows[next])
               : std::vector<double>{};
}

void MaxFlowTestOverlay::print_fine() {
    const auto flows = next_flows();
    if (flows.empty()) {
        return;
    }
    if (printer_.material() != run_.material) {
        set_error(
            fmt::format(fmt::runtime(lv_tr("This result is for {}. Pick that filament first.")),
                        run_.material));
        to_setup();
        return;
    }
    confirm(flows);
}

void MaxFlowTestOverlay::confirm(const std::vector<double>& flows) {
    const auto refused = refusal();
    if (printer_.preparing() || refused != ToolpathRefusal::Ok) {
        if (refused != ToolpathRefusal::Ok) {
            set_error(refusal_message(refused, printer_.machine_setup().macros));
        }
        return;
    }
    if (printer_.needs_filament()) {
        set_error(lv_tr("The test needs filament in the toolhead. Load it first."));
        return;
    }
    confirm_test_print(lv_tr("Print the max flow test?"),
                       lv_tr("Clear the bed first. The extruder may click on the last patches."),
                       printer_.machine_setup().macros, object_lifetime_.token(),
                       [this, flows]() { begin_print(flows); });
}

void MaxFlowTestOverlay::begin_print(const std::vector<double>& flows) {
    error_text_.clear();
    const auto area = tuning::print_area_of(get_printer_state());
    if (refusal() != ToolpathRefusal::Ok || !area) {
        publish();
        return;
    }
    const auto machine = printer_.machine_setup();
    pending_ = Run{flows, printer_.material(), printer_.catalog_id(), std::max(0, machine.tool)};
    auto p = params(machine, *area);
    p.safe_flow_mm3_s = std::min(kSafeFlowMm3S, flows.front());
    ToolpathPrinter::Request request;
    request.filename = flow_test::upload_filename();
    request.generate = [p, flows](const toolpath::PrintJob& job) mutable {
        static_cast<tuning::MachineSetup&>(p) = job.machine;
        p.max_accel_mm_s2 = job.max_accel_mm_s2;
        const auto patches = flow_test::layout(p, flows);
        return patches ? flow_test::generate_gcode(p, *patches) : std::string();
    };
    printer_.begin(request);
    publish();
}

void MaxFlowTestOverlay::on_ended() {
    // A canceled test still answers: the user stops it once the extruder gives up.
    stage_ = Pick;
    publish();
    // Off the print's own call stack: the job's observer is what asked.
    object_lifetime_.defer("MaxFlowTestOverlay::return_from_print", [this]() {
        if (auto* print_status = lazy_global_if_exists<PrintStatusPanel>()) {
            lv_obj_t* page = print_status->get_panel();
            if (page && helix::nav::is_in_stack(page)) {
                helix::nav::close_overlay(page);
            }
        }
        object_lifetime_.defer("MaxFlowTestOverlay::raise", [this]() {
            if (get_root() && helix::nav::is_in_stack(get_root())) {
                raise_to_top();
            } else {
                show(lv_screen_active());
            }
        });
    });
}

// What was printed

void MaxFlowTestOverlay::load_run() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !run_.flows.empty()) {
        return;
    }
    api->database_get_item(
        kDbNamespace, kDbKey,
        object_lifetime_.bg_cb(
            "MaxFlowTestOverlay::load_run",
            [this](const nlohmann::json& doc) {
                const nlohmann::json* flows = json_util::find_array(doc, "flows");
                if (!flows || !run_.flows.empty() || printer_.preparing()) {
                    return;
                }
                Run run;
                for (const auto& f : *flows) {
                    if (f.is_number() && max_flow::is_settable(f.get<double>())) {
                        run.flows.push_back(f.get<double>());
                    }
                }
                run.material = json_util::safe_string(doc, "material");
                run.catalog_id = json_util::safe_string(doc, "catalog_id");
                run.head = std::max(0, json_util::safe_int(doc, "head"));
                if (run.flows.empty() || run.material.empty() ||
                    run.flows.size() > static_cast<size_t>(flow_test::kPatches)) {
                    return;
                }
                run_ = std::move(run);
                publish();
            }),
        [](const MoonrakerError& err) {
            spdlog::debug("[MaxFlowTest] Nothing stored: {}", err.message);
        });
}

void MaxFlowTestOverlay::store_run() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->database_post_item(
        kDbNamespace, kDbKey,
        {{"flows", run_.flows},
         {"material", run_.material},
         {"catalog_id", run_.catalog_id},
         {"head", run_.head}},
        []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[MaxFlowTest] Could not store the test: {}", err.message);
        });
}

// The pick

void MaxFlowTestOverlay::to_setup() {
    stage_ = Setup;
    publish();
}

void MaxFlowTestOverlay::to_pick() {
    if (!run_.flows.empty()) {
        error_text_.clear();
        stage_ = Pick;
        publish();
    }
}

void MaxFlowTestOverlay::pick(int patch) {
    if (patch >= 0 && patch < static_cast<int>(run_.flows.size())) {
        picked_ = patch;
        publish();
    }
}

void MaxFlowTestOverlay::save() {
    if (picked_ < 0 || picked_ >= static_cast<int>(run_.flows.size())) {
        return;
    }
    const auto flow = static_cast<float>(run_.flows[static_cast<size_t>(picked_)]);
    const auto known = filament::find_material(run_.material);
    const std::string material = known ? std::string(known->name) : run_.material;
    auto& settings = MaterialSettingsManager::instance();
    const auto* stored = settings.get_override(material);
    filament::MaterialOverride edited = stored ? *stored : filament::MaterialOverride{};
    edited.max_flow_mm3_s = flow;
    settings.set_override(material, edited);
    const auto* now = settings.get_override(material);
    if (!now || now->max_flow_mm3_s != flow) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not save the limit."),
                                      6000);
        return;
    }
    const std::string label = max_flow::flow_label(flow);
    spdlog::info("[MaxFlowTest] {} saved for {}", label, material);
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(
            *api, "max_flow", fmt::format("{} {}", material, label),
            {{"material", material}, {"mm3_s", flow}});
    }
    const auto in_use = max_flow::limit_for(material, run_.catalog_id, run_.head);
    if (in_use.source == max_flow::Source::Hotend) {
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            fmt::format(
                fmt::runtime(lv_tr("Saved, but your toolhead's own limit of {} still applies.")),
                max_flow::flow_label(in_use.mm3_s))
                .c_str(),
            6000);
    } else {
        ToastManager::instance().show(
            ToastSeverity::SUCCESS,
            fmt::format(fmt::runtime(lv_tr("{} max flow saved: {}")), material, label).c_str(),
            3000);
    }
    start_mm3_s_ = 0.0;
    stage_ = Setup;
    if (get_root()) {
        helix::nav::close_overlay(get_root());
    }
}

// Publishing

void MaxFlowTestOverlay::set_error(const std::string& reason) {
    error_text_ = reason;
    publish();
}

void MaxFlowTestOverlay::publish_if_visible() {
    if (is_visible()) {
        publish();
    }
}

void MaxFlowTestOverlay::publish() {
    if (!subjects_initialized_) {
        return;
    }
    const auto refused = refusal();
    const bool busy = printer_.preparing();
    const auto machine = printer_.machine_setup();
    // Why it cannot print now outranks why the last try failed.
    const std::string message =
        busy ? std::string()
             : (refused != ToolpathRefusal::Ok ? refusal_message(refused, machine.macros)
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

    const double start = start_flow();
    lv_subject_set_string(&start_, max_flow::flow_label(static_cast<float>(start)).c_str());
    const auto limit =
        max_flow::limit_for(printer_.material(), printer_.catalog_id(), std::max(0, machine.tool));
    lv_subject_set_string(&source_, start_mm3_s_ > 0.0 ? lv_tr("Your start value")
                                                       : source_text(limit.source).c_str());
    std::string range;
    std::string time;
    std::string filament;
    const auto flows = flow_test::wide_flows(start, max_flow::kMaxSettableMm3S);
    if (!flows.empty()) {
        range = fmt::format("{} - {} mm³/s", flow_test::flow_text(flows.front()),
                            flow_test::flow_text(flows.back()));
    }
    if (const auto area = tuning::print_area_of(get_printer_state())) {
        auto p = params(machine, *area);
        p.safe_flow_mm3_s = flows.empty() ? kSafeFlowMm3S : std::min(kSafeFlowMm3S, flows.front());
        if (const auto patches = flow_test::layout(p, flows)) {
            time = fmt::format(fmt::runtime(lv_tr("about {} min")),
                               (flow_test::estimate_print_seconds(p, *patches) + 59) / 60);
            const float grams = filament::file_weight_g(0.0, flow_test::filament_mm(p, *patches),
                                                        printer_.material());
            filament = grams > 0.0f ? fmt::format("{:.0f} g", grams) : std::string();
        }
    }
    lv_subject_set_string(&range_, range.c_str());
    lv_subject_set_string(&time_, time.c_str());
    lv_subject_set_string(&filament_, filament.c_str());

    const int count = static_cast<int>(run_.flows.size());
    lv_subject_set_int(&has_run_, count > 0 ? 1 : 0);
    lv_subject_set_int(&count_, count);
    for (int i = 0; i < flow_test::kPatches; ++i) {
        const auto at = static_cast<size_t>(i);
        lv_subject_set_string(&patch_[at],
                              i < count ? flow_test::flow_text(run_.flows[at]).c_str() : "");
    }
    lv_subject_set_int(&picked_subject_, picked_);
    lv_subject_set_int(&no_fine_, next_flows().empty() ? 1 : 0);
    std::string save = lv_tr("Save");
    std::string note;
    if (picked_ >= 0 && picked_ < count) {
        const auto flow = static_cast<float>(run_.flows[static_cast<size_t>(picked_)]);
        save = fmt::format(fmt::runtime(lv_tr("Save {}")), max_flow::flow_label(flow));
        if (picked_ == count - 1) {
            note = lv_tr("The highest patch is clean, so the real limit may be higher. "
                         "Print again and start from this value.");
        } else if (!next_flows().empty()) {
            note = lv_tr("Save it, or print finer steps up to the next patch.");
        } else {
            note = lv_tr("This is as fine as the test goes.");
        }
    }
    lv_subject_set_string(&save_text_, save.c_str());
    lv_subject_set_string(&note_, note.c_str());
    lv_subject_set_int(&stage_subject_, stage_);
}

void open_max_flow_test_overlay() {
    get_max_flow_test_overlay().to_setup();
    get_max_flow_test_overlay().show(lv_screen_active());
}

} // namespace helix::ui
