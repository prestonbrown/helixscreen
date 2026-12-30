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
#include "preset_materials.h"
#include "print_area.h"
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

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kDbNamespace = "helix-screen";
constexpr const char* kDbKey = "max_flow_test";
/// What the range is set around for a material nobody states a limit for.
constexpr double kUnknownLimitMm3S = 8.0;
/// The numbers and the prime line print no faster than this.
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
        return lv_tr("Around your saved limit");
    case max_flow::Source::Product:
    case max_flow::Source::Type:
    case max_flow::Source::Family:
        return lv_tr("Around OrcaSlicer's limit for this material");
    case max_flow::Source::Hotend:
        return lv_tr("Around your toolhead's limit");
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
                                     [this]() { publish(); },
                                     [this](const std::string& reason) {
                                         pending_ = {};
                                         set_error(reason);
                                     },
                                     [this](PrintJobState state) { on_ended(state); }}) {}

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
    UI_MANAGED_SUBJECT_STRING(low_, low_buf_, "", "flow_test_low", subjects_);
    UI_MANAGED_SUBJECT_STRING(high_, high_buf_, "", "flow_test_high", subjects_);
    UI_MANAGED_SUBJECT_STRING(source_, source_buf_, "", "flow_test_source", subjects_);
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

    duration_observer_ = observe<int>(
        state.print_state().get_print_duration_subject(), this,
        [](MaxFlowTestOverlay* self, int) { self->check_pending(); },
        state.get_subjects_lifetime());
    progress_observer_ = observe<int>(
        state.print_state().get_print_progress_subject(), this,
        [](MaxFlowTestOverlay* self, int) { self->check_pending(); },
        state.get_subjects_lifetime());

    // Runs from StaticSubjectRegistry::deinit_all(), which may come after
    // StaticPanelRegistry has destroyed the overlay.
    StaticSubjectRegistry::instance().register_deinit("MaxFlowTestOverlay", []() {
        if (auto* self = lazy_global_if_exists<MaxFlowTestOverlay>()) {
            self->lanes_observer_.reset();
            self->lifecycle_observer_.reset();
            self->duration_observer_.reset();
            self->progress_observer_.reset();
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
        {"on_flow_test_low_step",
         [](lv_event_t* e) {
             get_max_flow_test_overlay().step_end(End::Low, event_user_int(e).value_or(0));
         }},
        {"on_flow_test_high_step",
         [](lv_event_t* e) {
             get_max_flow_test_overlay().step_end(End::High, event_user_int(e).value_or(0));
         }},
        {"on_flow_test_low_type",
         [](lv_event_t*) { get_max_flow_test_overlay().type_end(End::Low); }},
        {"on_flow_test_high_type",
         [](lv_event_t*) { get_max_flow_test_overlay().type_end(End::High); }},
        {"on_flow_test_print", [](lv_event_t*) { get_max_flow_test_overlay().print_range(); }},
        {"on_flow_test_to_pick", [](lv_event_t*) { get_max_flow_test_overlay().to_pick(); }},
        {"on_flow_test_to_setup", [](lv_event_t*) { get_max_flow_test_overlay().print_again(); }},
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
    own_range_.reset();
    publish();
}

void MaxFlowTestOverlay::pick_lane(lv_obj_t* row) {
    pick_toolpath_lane(row, printer_.lanes(), printer_.lane(), nullptr,
                       [this](std::optional<int> slot) {
                           if (slot) {
                               printer_.select_lane(*slot);
                               own_range_.reset();
                               publish();
                           }
                       });
}

double MaxFlowTestOverlay::ceiling() const {
    auto& motion = get_printer_state().motion_state();
    auto p = params(printer_.machine_setup(), {});
    if (const auto* accel = get_toolpath_accel_limit()) {
        p.max_accel_mm_s2 = accel->own();
    }
    return std::clamp(
        flow_test::flow_ceiling(p, lv_subject_get_int(motion.get_max_velocity_subject())), 2.0,
        static_cast<double>(max_flow::kMaxSettableMm3S));
}

flow_test::Range MaxFlowTestOverlay::range() const {
    if (own_range_) {
        return flow_test::clamped(*own_range_, ceiling());
    }
    const int head = std::max(0, printer_.machine_setup().tool);
    const auto limit = max_flow::limit_for(printer_.material(), printer_.catalog_id(), head);
    const bool own =
        limit.source == max_flow::Source::User || limit.source == max_flow::Source::Hotend;
    return flow_test::clamped(
        flow_test::range_around(
            limit.known() ? static_cast<double>(limit.mm3_s) : kUnknownLimitMm3S, own),
        ceiling());
}

void MaxFlowTestOverlay::set_end(End end, double mm3_s) {
    auto ends = range();
    (end == End::Low ? ends.low : ends.high) = mm3_s;
    own_range_ = flow_test::clamped(ends, ceiling());
    publish();
}

void MaxFlowTestOverlay::step_end(End end, int steps) {
    const auto ends = range();
    const double now = end == End::Low ? ends.low : ends.high;
    set_end(end, now + steps * (now + std::min(steps, 0) < 10.0 ? 0.5 : 1.0));
}

void MaxFlowTestOverlay::type_end(End end) {
    const auto ends = range();
    const auto top = static_cast<float>(ceiling());
    const auto reach = static_cast<float>(flow_test::kMinReach);
    ui_keypad_config_t config{};
    config.min_value = end == End::Low ? 1.0f : static_cast<float>(ends.low) * reach;
    config.max_value = end == End::Low ? top / reach : top;
    config.allow_decimal = true;
    config.max_fraction_digits = 1;
    config.title_label = end == End::Low ? lv_tr("Lowest") : lv_tr("Highest");
    config.unit_label = "mm³/s";
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [this, end, token = object_lifetime_.token()](float v) {
        if (!token.expired()) {
            set_end(end, static_cast<double>(v));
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
    const auto flows = flow_test::flows_over(range());
    return printer_.refusal(
        area && flow_test::layout(params(printer_.machine_setup(), *area), flows), true);
}

// The print

void MaxFlowTestOverlay::print_range() {
    confirm(flow_test::flows_over(range()));
}

std::vector<double> MaxFlowTestOverlay::next_flows() const {
    const auto next = static_cast<size_t>(picked_ + 1);
    return picked_ >= 0 && next < run_.flows.size() && run_.flows[next] <= ceiling()
               ? flow_test::flows_over({run_.flows[next - 1], run_.flows[next]})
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
    to_setup(); // which shows why a print did not start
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
    pending_ = Run{flows, printer_.material(), printer_.catalog_id(), std::max(0, machine.tool),
                   !printer_.lane() && printer_.catalog_id().empty()};
    auto p = params(machine, *area);
    p.safe_flow_mm3_s = std::min(kSafeFlowMm3S, flows.front());
    const auto planned = flow_test::layout(p, flows);
    pending_seconds_ = planned ? flow_test::first_patch_seconds(p, *planned) : 0;
    ToolpathPrinter::Request request;
    request.filename = flow_test::upload_filename();
    request.generate = [p, flows](const toolpath::PrintJob& job) mutable {
        static_cast<tuning::MachineSetup&>(p) = job.machine;
        p.max_accel_mm_s2 = job.max_accel_mm_s2;
        p.filament_tool = job.filament_tool;
        const auto patches = flow_test::layout(p, flows);
        if (!patches) {
            return std::string();
        }
        std::string gcode = flow_test::generate_gcode(p, *patches);
        toolpath::tool_usage(job, flow_test::filament_mm(p, *patches), 0.0,
                             [&gcode](std::string_view line) {
                                 gcode += line;
                                 gcode += '\n';
                             });
        return gcode;
    };
    printer_.begin(request);
    publish();
}

void MaxFlowTestOverlay::check_pending() {
    if (pending_.flows.empty() || printer_.preparing()) {
        return;
    }
    // The duration runs through a start macro's purge and a filament change, in which the file does
    // not advance; the progress may still be the last print's when this one starts. The patches
    // take equal shares of the file.
    auto& print = get_printer_state().print_state();
    const int share = 100 / static_cast<int>(pending_.flows.size()) + 1;
    if (lv_subject_get_int(print.get_print_duration_subject()) >= pending_seconds_ &&
        lv_subject_get_int(print.get_print_progress_subject()) >= share) {
        keep_pending();
    }
}

void MaxFlowTestOverlay::keep_pending() {
    run_ = std::move(pending_);
    pending_ = {};
    picked_ = -1;
    store_run();
    publish();
}

void MaxFlowTestOverlay::on_ended(PrintJobState state) {
    if (state == PrintJobState::COMPLETE && !pending_.flows.empty()) {
        keep_pending();
    }
    // A canceled test still answers: the user stops it once the extruder gives up. One that ended
    // before its first patch has nothing to pick, and the run before it stays.
    if (pending_.flows.empty()) {
        stage_ = Pick;
    } else {
        pending_ = {};
        stage_ = Setup;
        error_text_ = lv_tr("The print ended before any layer was printed. Nothing was changed.");
    }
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
                run.from_button = json_util::safe_bool(doc, "from_button");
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
         {"head", run_.head},
         {"from_button", run_.from_button}},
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

void MaxFlowTestOverlay::print_again() {
    if (picked_ >= 0 && picked_ == static_cast<int>(run_.flows.size()) - 1 &&
        printer_.material() == run_.material) {
        const double clean = run_.flows.back();
        own_range_ = flow_test::clamped({clean, clean * 2.0}, ceiling());
    }
    to_setup();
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

bool MaxFlowTestOverlay::save_limit(const std::string& material, float mm3_s) {
    auto& settings = MaterialSettingsManager::instance();
    const auto* stored = settings.get_override(material);
    filament::MaterialOverride edited = stored ? *stored : filament::MaterialOverride{};
    edited.max_flow_mm3_s = mm3_s;
    settings.set_override(material, edited);
    const auto* now = settings.get_override(material);
    return now && now->max_flow_mm3_s == mm3_s;
}

void MaxFlowTestOverlay::save() {
    if (picked_ < 0 || picked_ >= static_cast<int>(run_.flows.size())) {
        return;
    }
    const auto flow = static_cast<float>(run_.flows[static_cast<size_t>(picked_)]);
    const auto known = filament::find_material(run_.material);
    const std::string material = known ? std::string(known->name) : run_.material;
    std::string saved_for;
    for (const auto& name : run_.from_button ? presets::button_materials(material)
                                             : std::vector<std::string>{material}) {
        if (!save_limit(name, flow)) {
            ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not save the limit."),
                                          6000);
            return;
        }
        saved_for += (saved_for.empty() ? "" : "/") + name;
    }
    const std::string label = max_flow::flow_label(flow);
    spdlog::info("[MaxFlowTest] {} saved for {}", label, saved_for);
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(
            *api, "max_flow", fmt::format("{} {}", saved_for, label),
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
            fmt::format(fmt::runtime(lv_tr("{} max flow saved: {}")), saved_for, label).c_str(),
            3000);
    }
    own_range_.reset();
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

    const auto ends = range();
    lv_subject_set_string(&low_, max_flow::flow_label(static_cast<float>(ends.low)).c_str());
    lv_subject_set_string(&high_, max_flow::flow_label(static_cast<float>(ends.high)).c_str());
    const auto limit =
        max_flow::limit_for(printer_.material(), printer_.catalog_id(), std::max(0, machine.tool));
    lv_subject_set_string(&source_,
                          own_range_ ? lv_tr("Your own range") : source_text(limit.source).c_str());
    std::string time;
    std::string filament;
    const auto flows = flow_test::flows_over(ends);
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
                         "Print again to test above it.");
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
