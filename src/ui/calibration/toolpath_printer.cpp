// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolpath_printer.h"

#include "ui_filament_slot_picker.h"
#include "ui_panel_print_select.h"
#include "ui_print_start_controller.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/data_root_resolver.h"
#include "core/http_executor.h"
#include "core/observer_factory.h"
#include "filament_database.h"
#include "filament_op_heater.h"
#include "i_moonraker_api.h"
#include "klipper_extruder_naming.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "nozzle_size.h"
#include "pa_tower_start.h"
#include "preset_materials.h"
#include "print_area.h"
#include "print_job_state.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_state.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <utility>

namespace helix::ui {

namespace {

constexpr const char* kLogTag = "[ToolpathPrinter]";
/// How far a configured filament may be from the toolpaths' 1.75 mm.
constexpr float kDiameterToleranceMm = 0.1f;

/// What a lane's filament prints at: its own values, else its material's. nullopt when
/// neither says, as for a lane with no material set.
std::optional<presets::SlotTemps> lane_temps(const SlotInfo& info) {
    presets::SlotTemps temps{info.nozzle_print_temp(), info.bed_temp};
    if (const auto material = filament::find_material(info.material)) {
        temps.nozzle = temps.nozzle > 0 ? temps.nozzle : material->nozzle_recommended();
        temps.bed = temps.bed > 0 ? temps.bed : material->bed_temp;
    }
    return temps.nozzle > 0 && temps.bed > 0 ? std::optional(temps) : std::nullopt;
}

std::optional<helix::AvailableSlot> find_lane(const std::vector<helix::AvailableSlot>& slots,
                                              std::optional<int> slot) {
    const auto it = std::find_if(slots.begin(), slots.end(),
                                 [slot](const auto& s) { return slot && s.slot_index == *slot; });
    return it == slots.end() ? std::nullopt : std::optional(*it);
}

} // namespace

ToolpathPrinter::ToolpathPrinter(PrinterState& state, Events events)
    : state_(state), events_(std::move(events)) {}

// The filament

void ToolpathPrinter::select_preset(int slot) {
    if (slot >= 0 && slot < presets::kPresetCount) {
        preset_ = slot;
    }
}

std::vector<helix::AvailableSlot> ToolpathPrinter::lanes() const {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || backend->is_bypass_active() || ToolState::instance().has_multiple_extruders()) {
        return {};
    }
    auto slots = AmsState::instance().collect_available_slots();
    const auto unusable = [backend](const helix::AvailableSlot& s) {
        return s.is_empty || s.is_external_spool() || !s.unavailable_reason.empty() ||
               s.current_tool_mapping < 0 || !lane_temps(backend->get_slot_info(s.slot_index));
    };
    slots.erase(std::remove_if(slots.begin(), slots.end(), unusable), slots.end());
    return slots;
}

std::optional<helix::AvailableSlot> ToolpathPrinter::lane() const {
    const auto slots = lanes();
    if (slots.empty()) {
        return std::nullopt;
    }
    if (const auto picked = find_lane(slots, lane_)) {
        return picked;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend->is_filament_loaded()) {
        if (const auto loaded = find_lane(slots, backend->get_current_slot())) {
            return loaded;
        }
    }
    return slots.front();
}

std::vector<helix::AvailableSlot> ToolpathPrinter::marks_lanes() const {
    const auto part = lane();
    if (!part) {
        return {};
    }
    auto slots = lanes();
    const auto unlike = [&part](const helix::AvailableSlot& s) {
        // One tool feeds one lane, so a lane on the part's own tool cannot be changed to.
        return s.current_tool_mapping == part->current_tool_mapping ||
               !filament::find_material(s.material) || !filament::find_material(part->material) ||
               !filament::are_materials_compatible(s.material, part->material);
    };
    slots.erase(std::remove_if(slots.begin(), slots.end(), unlike), slots.end());
    return slots;
}

std::optional<helix::AvailableSlot> ToolpathPrinter::marks_lane() const {
    return marks_lane_ ? find_lane(marks_lanes(), marks_lane_) : std::nullopt;
}

std::string ToolpathPrinter::material() const {
    const auto from = lane();
    return from ? from->material : presets::name(preset_);
}

tuning::MachineSetup ToolpathPrinter::machine_setup() const {
    tuning::MachineSetup m;
    auto temps = presets::slot_temps(preset_);
    if (const auto from = lane()) {
        temps = lane_temps(AmsState::instance().get_backend()->get_slot_info(from->slot_index));
    }
    if (temps) {
        m.nozzle_temp = temps->nozzle;
        m.bed_temp = temps->bed;
    }
    m.heated_bed = state_.get_discovery().has_heater_bed();
    m.material = material();
    m.heater = state_.temperature_state().active_extruder_name();
    if (m.heater.empty()) {
        m.heater = "extruder";
    }
    if (ToolState::instance().has_multiple_extruders()) {
        m.tool = tool_number_for_extruder(m.heater).value_or(0);
        const AmsBackend* backend = AmsState::instance().get_backend();
        // HEAD_LABEL_OK: with no AMS backend a tool is a head
        m.select_head_gcode = backend ? backend->head_select_gcode(m.tool)
                                      : "T" + std::to_string(m.tool); // DISPLAY_NUMBERING_OK: gcode
    }
    add_test_print_commands(m);
    if (const auto from = lane()) {
        m.start_tool = from->current_tool_mapping;
    }
    return m;
}

bool ToolpathPrinter::needs_filament() const {
    // A picked lane is loaded by the print itself.
    return !lane() && tower_head_empty(machine_setup().tool);
}

// The printer

bool ToolpathPrinter::job_holds() const {
    return job_holds_machine(state_.print_state().get_print_lifecycle());
}

float ToolpathPrinter::nozzle_mm() const {
    const std::string& extruder = state_.temperature_state().active_extruder_name();
    return static_cast<float>(
        nozzle_size::head_nozzle(nozzle_size::inputs_from_state(state_),
                                 tool_number_for_extruder(extruder).value_or(0))
            .value_or(nozzle_size::kDefaultNozzleMm));
}

ToolpathRefusal ToolpathPrinter::refusal(bool fits, bool has_toolpath) const {
    if (job_holds()) {
        return ToolpathRefusal::JobHoldsMachine;
    }
    const FilamentOpHeater* heater = get_filament_op_heater();
    if (!printer_reachable(state_) || (heater && heater->pending())) {
        return ToolpathRefusal::NotReady;
    }
    if (!fits) {
        return ToolpathRefusal::DoesNotFit;
    }
    if (!has_toolpath) {
        return ToolpathRefusal::NoToolpath;
    }
    if (std::fabs(state_.get_discovery().filament_diameter_mm() - 1.75f) > kDiameterToleranceMm) {
        return ToolpathRefusal::Filament;
    }
    if (!test_print_start_refusal(machine_setup().macros).empty()) {
        return ToolpathRefusal::StartCommands;
    }
    return ToolpathRefusal::Ok;
}

// The print

void ToolpathPrinter::begin(const Request& request) {
    if (preparing_) {
        return;
    }
    request_ = request;
    preparing_ = true;
    max_accel_ = 0.0;
    const auto gen = ++gen_;
    if (const std::string blocked = AmsState::instance().nozzle_heat_blocked_reason();
        !blocked.empty()) {
        fail(blocked);
        return;
    }
    const auto area = tuning::print_area_of(state_);
    if (!area) {
        fail(lv_tr("The printer is not ready."));
        return;
    }
    toolpath::PrintJob job;
    job.machine = machine_setup();
    if (job.machine.tool >= 0 && job.machine.select_head_gcode.empty()) {
        fail(lv_tr("The printer did not say how to pick up this toolhead yet. Try again once "
                   "its filament system has finished connecting."));
        return;
    }
    job.bed = *area;
    job.fan_percent = tuning::fan_percent_for(job.machine.material);
    const int tool = tool_number_for_extruder(job.machine.heater).value_or(0);
    routing_.clear();
    if (const auto from = lane()) {
        const AmsBackend* backend = AmsState::instance().get_backend();
        const auto use = [&](const helix::AvailableSlot& s, std::optional<int>& file_tool) {
            file_tool = s.current_tool_mapping;
            routing_[s.current_tool_mapping] = s.slot_index;
            const float limit =
                max_flow::limit_for(s.material, backend->get_slot_info(s.slot_index).catalog_id,
                                    tool)
                    .mm3_s;
            // One limit for the whole file: the slower filament's. 0 is no limit known.
            if (limit > 0 && (job.max_flow_mm3_s <= 0 || limit < job.max_flow_mm3_s)) {
                job.max_flow_mm3_s = limit;
            }
        };
        use(*from, job.filament_tool);
        if (const auto marks = marks_lane()) {
            use(*marks, job.marks_tool);
        }
    } else {
        const int head = std::max(0, job.machine.tool);
        routing_[head] = head;
        const auto branded = MaterialSettingsManager::instance().get_preset_filament(preset_);
        job.max_flow_mm3_s =
            max_flow::limit_for(job.machine.material,
                                branded ? branded->filament_id : std::string(), tool)
                .mm3_s;
    }
    job.clear_skew = request.clear_skew;
    job.define_object = state_.get_discovery().has_exclude_object();

    const std::string dir = get_helix_cache_dir(std::string(request.model->object));
    if (dir.empty()) {
        fail(lv_tr("No room to write the print file."));
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        fail(lv_tr("No connection to the printer."));
        return;
    }
    api->advanced().get_machine_limits(
        lifetime_.bg_cb("ToolpathPrinter::limits",
                        [this, job, dir, gen](const MachineLimits& limits) {
                            if (gen == gen_ && preparing_) {
                                auto limited = job;
                                limited.max_accel_mm_s2 = limits.max_accel;
                                max_accel_ = limits.max_accel;
                                write(limited, dir);
                            }
                        }),
        lifetime_.bg_cb("ToolpathPrinter::limits_failed", [this, gen](const MoonrakerError& err) {
            // The print sets its own acceleration, so without the
            // printer's there would be none to put back.
            if (gen == gen_ && preparing_) {
                fail(err.message);
            }
        }));
}

void ToolpathPrinter::write(const toolpath::PrintJob& job, const std::string& dir) {
    const std::string source = asset_path(request_.asset);
    const std::string thumbnail =
        request_.thumbnail_asset.empty() ? std::string() : asset_path(request_.thumbnail_asset);
    const std::string out = dir + "/" + request_.filename;
    spdlog::info("{} Writing {} from {}", kLogTag, request_.filename, source);
    // A megabyte of moves to unpack and place: off the UI thread.
    helix::http::HttpExecutor::slow().submit([this, tok = lifetime_.token(), gen = gen_, job,
                                              model = request_.model, source, thumbnail, out]() {
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        const auto sink = [&file](std::string_view line) { file << line << '\n'; };
        // A print without its picture is still the print.
        if (!thumbnail.empty() && !toolpath::lines_of_file(thumbnail)(sink)) {
            spdlog::warn("[ToolpathPrinter] {} is missing", thumbnail);
        }
        bool ok =
            file.good() && toolpath::assemble(*model, toolpath::lines_of_file(source), job, sink);
        file.close();
        ok = ok && file.good();
        tok.defer("ToolpathPrinter::written", [this, ok, gen, out]() {
            if (gen != gen_ || !preparing_) {
                return;
            }
            if (ok) {
                upload(out);
            } else {
                std::remove(out.c_str());
                fail(lv_tr("Could not write the print file."));
            }
        });
    });
}

void ToolpathPrinter::upload(const std::string& local_path) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        std::remove(local_path.c_str());
        fail(lv_tr("No connection to the printer."));
        return;
    }
    api->transfers().upload_file_from_path(
        "gcodes", request_.filename, local_path,
        lifetime_.bg_cb("ToolpathPrinter::uploaded",
                        [this, local_path, gen = gen_]() {
                            std::remove(local_path.c_str());
                            if (gen == gen_ && preparing_) {
                                start();
                            }
                        }),
        lifetime_.bg_cb("ToolpathPrinter::upload_failed",
                        [this, local_path, gen = gen_](const MoonrakerError& err) {
                            std::remove(local_path.c_str());
                            if (gen == gen_ && preparing_) {
                                fail(err.message);
                            }
                        }));
}

void ToolpathPrinter::start() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        fail(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds()) {
        delete_uploaded_file();
        fail(lv_tr("A print is already running."));
        return;
    }
    if (events_.on_starting) {
        events_.on_starting();
    }
    // Watched before the start, so the first "printing" report cannot slip past.
    saw_printing_ = false;
    watch_job();
    auto on_failed = [this, gen = gen_](const std::string& message) {
        if (gen != gen_ || !preparing_) {
            return;
        }
        print_state_observer_.reset();
        start_observer_.reset();
        delete_uploaded_file();
        fail(message.empty() ? std::string(lv_tr("The printer did not start the print."))
                             : message);
    };
    // The ordinary start path, so a toolchanger's extruder map and the pre-start sends
    // apply as to any print.
    auto* select_panel = find_print_select_panel();
    if (auto* controller = select_panel ? select_panel->get_print_start_controller() : nullptr) {
        watch_start(on_failed);
        std::set<int> tools;
        for (const auto& [tool, slot] : routing_) {
            tools.insert(tool);
        }
        controller->initiate_reprint_with_routing(
            request_.filename, tools, routing_, []() {},
            [tok = lifetime_.token(), on_failed]() {
                tok.defer("ToolpathPrinter::start_failed", [on_failed]() { on_failed({}); });
            });
        return;
    }
    api->job().start_print(
        request_.filename, []() {},
        lifetime_.bg_cb("ToolpathPrinter::start_failed",
                        [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void ToolpathPrinter::fail(const std::string& reason) {
    spdlog::warn("{} {}: {}", kLogTag, request_.filename, reason);
    preparing_ = false;
    if (events_.on_failed) {
        events_.on_failed(reason);
    }
}

void ToolpathPrinter::put_back_max_accel() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || max_accel_ <= 0.0) {
        return;
    }
    MachineLimits limits;
    limits.max_accel = max_accel_;
    api->advanced().set_machine_limits(
        limits, []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[ToolpathPrinter] Could not put the acceleration limit back: {}",
                         err.message);
        });
}

void ToolpathPrinter::delete_uploaded_file() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->files().delete_file(
        "gcodes/" + request_.filename, []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[ToolpathPrinter] Could not delete the print file: {}", err.message);
        });
}

// The job

void ToolpathPrinter::watch_job() {
    // RAW_PRINT_STATE_OK: follows the printer's own job for the uploaded file, from the
    // edge Klipper accepts it to the edge it ends, error included.
    print_state_observer_ = observe_print_state(
        state_.print_state().get_print_state_enum_subject(), this,
        [](ToolpathPrinter* self, PrintJobState s) { self->on_print_state(s); },
        state_.get_subjects_lifetime());
}

void ToolpathPrinter::watch_start(std::function<void(const std::string&)> on_failed) {
    start_observer_ = observe<int>(
        state_.print_state().get_preparing_epoch_subject(), this,
        [on_failed = std::move(on_failed), armed = false](ToolpathPrinter* self,
                                                          int epoch) mutable {
            if (epoch != 0) {
                armed = true;
            } else if (armed && self->state_.print_state().last_preparing_exit() !=
                                    PreparingExit::Confirmed) {
                const auto fail = on_failed; // it drops this observer
                fail({});
            }
        },
        state_.get_subjects_lifetime());
}

bool ToolpathPrinter::resume(const std::string& filename, double max_accel) {
    request_ = {};
    request_.filename = filename;
    max_accel_ = max_accel;
    const std::string& file = state_.print_state().get_effective_print_filename();
    saw_printing_ = file.find(filename) != std::string::npos;
    watch_job();
    return saw_printing_;
}

void ToolpathPrinter::on_print_state(PrintJobState job) {
    const std::string& file = state_.print_state().get_effective_print_filename();
    if (printer_has_job(job)) {
        if (!saw_printing_ && file.find(request_.filename) != std::string::npos) {
            saw_printing_ = true;
            preparing_ = false;
            if (events_.on_printing) {
                events_.on_printing();
            }
        }
        return;
    }
    // A finished state from an earlier print is still showing until ours starts.
    if (!saw_printing_) {
        return;
    }
    saw_printing_ = false;
    print_state_observer_.reset();
    start_observer_.reset();
    if (!request_.keep_file) {
        delete_uploaded_file();
    }
    if (job != PrintJobState::COMPLETE) {
        put_back_max_accel();
    }
    if (events_.on_ended) {
        events_.on_ended(job);
    }
}

void pick_toolpath_lane(lv_obj_t* trigger, const std::vector<helix::AvailableSlot>& slots,
                        const std::optional<helix::AvailableSlot>& current,
                        const char* extra_choice,
                        std::function<void(std::optional<int> slot)> on_pick) {
    // Never destroyed: its destructor deletes LVGL objects, and a static's runs after
    // lv_deinit() has freed them.
    static FilamentSlotPicker* picker = new FilamentSlotPicker();
    FilamentSlotPicker::Selection selected;
    if (current) {
        selected.slot_index = current->slot_index;
        selected.backend_index = current->backend_index;
    }
    FilamentSlotPicker::Options options;
    options.highlight_trigger = false;
    if (extra_choice) {
        options.extra_choice = extra_choice;
    }
    options.cancel_choice = lv_tr("Cancel");
    picker->show(
        lv_screen_active(), trigger, slots, selected,
        [on_pick = std::move(on_pick)](const FilamentSlotPicker::Selection& sel) {
            on_pick(sel.is_extra ? std::nullopt : std::optional(sel.slot_index));
        },
        options);
}

} // namespace helix::ui
