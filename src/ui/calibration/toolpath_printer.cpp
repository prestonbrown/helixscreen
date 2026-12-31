// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolpath_printer.h"

#include "ui_filament_slot_picker.h"
#include "ui_panel_print_select.h"
#include "ui_print_start_controller.h"

#include "active_material_provider.h"
#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/data_root_resolver.h"
#include "core/http_executor.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "filament_op_heater.h"
#include "flow_ratio.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "max_flow_test.h"
#include "nozzle_size.h"
#include "pa_pattern_test.h"
#include "pa_tower_start.h"
#include "panel_widget_manager.h"
#include "preset_materials.h"
#include "print_area.h"
#include "print_job_state.h"
#include "print_lifecycle_state.h"
#include "print_start_watch.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "skew_ring_print.h"
#include "test_cube_print.h"
#include "tool_state.h"
#include "translation_loader.h"
#include "wall_speed_test.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kLogTag = "[ToolpathPrinter]";
constexpr const char* kAccelLogTag = "[ToolpathAccelLimit]";
/// Whether a test print sets @p accel for its own moves.
bool is_test_accel(double accel) {
    return toolpath::is_print_accel(accel) || std::fabs(accel - flow_test::kAccelMmS2) < 1.0 ||
           std::fabs(accel - wall_test::kAccelMmS2) < 1.0 || pa_pattern::is_pattern_accel(accel);
}

constexpr const char* kAccelDbNamespace = "helix-screen";
constexpr const char* kAccelDbKey = "toolpath_prints";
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

/// max_accel of the printer's configuration, which holds it as text; 0 when it has none.
double configured_accel(const nlohmann::json& config) {
    const auto* printer = json_util::find_object(config, "printer");
    return printer ? text_io::parse_leading<double>(json_util::safe_string(*printer, "max_accel"))
                         .value_or(0.0)
                   : 0.0;
}

} // namespace

// The acceleration limit

ToolpathAccelLimit* get_toolpath_accel_limit() {
    return PanelWidgetManager::instance().shared_resource<ToolpathAccelLimit>();
}

ToolpathAccelLimit::ToolpathAccelLimit(PrinterState& state) : state_(state) {
    // RAW_PRINT_STATE_OK: follows the printer's own job, whoever started it.
    print_state_observer_ = observe_print_state(
        state_.print_state().get_print_state_enum_subject(), this,
        [](ToolpathAccelLimit* self, PrintJobState s) { self->on_print_state(s); },
        state_.get_subjects_lifetime());
}

bool ToolpathAccelLimit::names_toolpath_print() const {
    const std::string& file = state_.print_state().get_effective_print_filename();
    return file.find(test_cube::kUploadFilename) != std::string::npos ||
           file.find(skew_ring::upload_filename()) != std::string::npos ||
           file.find(flow_test::upload_filename()) != std::string::npos ||
           file.find(wall_test::upload_filename()) != std::string::npos ||
           file.find(pa_pattern::upload_filename()) != std::string::npos;
}

void ToolpathAccelLimit::load(IMoonrakerAPI& api) {
    // RAW_PRINT_STATE_OK: the printer's own job, whoever started it.
    const auto job_now = [this]() { return state_.print_state().get_print_job_state(); };
    loaded_ = true;
    following_ = printer_has_job(job_now()) && names_toolpath_print();
    const auto adopt = [this, job_now, gen = ++load_gen_](double stored) {
        if (gen != load_gen_) {
            return;
        }
        if (stored > 0.0) {
            own_ = stored;
        }
        if (printer_has_job(job_now())) {
            return; // homing or a start macro may hold the limit down
        }
        read(
            [this, job_now, gen](double own, double live) {
                const PrintJobState job = job_now();
                if (gen != load_gen_ || printer_has_job(job)) {
                    return;
                }
                if (job != PrintJobState::CANCELLED && job != PrintJobState::ERROR) {
                    remember(own);
                } else if (names_toolpath_print() && is_test_accel(live) && own != live) {
                    put_back(own);
                }
            },
            [](const std::string&) {});
    };
    api.database_get_item(
        kAccelDbNamespace, kAccelDbKey,
        lifetime_.bg_cb("ToolpathAccelLimit::load",
                        [adopt](const nlohmann::json& doc) {
                            adopt(json_util::safe_double(doc, "max_accel"));
                        }),
        lifetime_.bg_cb("ToolpathAccelLimit::load_failed", [adopt](const MoonrakerError& err) {
            spdlog::debug("[ToolpathAccelLimit] Nothing stored: {}", err.message);
            adopt(0.0);
        }));
}

void ToolpathAccelLimit::read(OnLimit on_limit, OnFailed on_failed) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        on_failed(lv_tr("No connection to the printer."));
        return;
    }
    api->advanced().get_machine_limits(
        lifetime_.bg_cb("ToolpathAccelLimit::live",
                        [this, on_limit, on_failed](const MachineLimits& limits) {
                            const double live = limits.max_accel;
                            if (!is_test_accel(live)) {
                                on_limit(live, live);
                                return;
                            }
                            // The printer's own limit may be the same number.
                            read_configured(
                                [this, on_limit, on_failed, live](double configured) {
                                    if (std::fabs(configured - live) < 1.0) {
                                        on_limit(live, live);
                                    } else if (own_ > 0.0 || configured > 0.0) {
                                        on_limit(own_ > 0.0 ? own_ : configured, live);
                                    } else {
                                        on_failed(lv_tr("The printer is not ready."));
                                    }
                                },
                                on_failed);
                        }),
        lifetime_.bg_cb("ToolpathAccelLimit::live_failed",
                        [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void ToolpathAccelLimit::read_configured(std::function<void(double)> on_value, OnFailed on_failed) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        on_failed(lv_tr("No connection to the printer."));
        return;
    }
    api->query_configfile(
        lifetime_.bg_cb(
            "ToolpathAccelLimit::configured",
            [on_value](const nlohmann::json& config) { on_value(configured_accel(config)); }),
        lifetime_.bg_cb("ToolpathAccelLimit::configured_failed",
                        [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void ToolpathAccelLimit::remember(double own) {
    ++load_gen_; // what is still being read is older
    if (own_ == own) {
        return;
    }
    own_ = own;
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        api->database_post_item(
            kAccelDbNamespace, kAccelDbKey, {{"max_accel", own}}, []() {},
            [](const MoonrakerError& err) {
                spdlog::warn("[ToolpathAccelLimit] Could not store the limit: {}", err.message);
            });
    }
}

void ToolpathAccelLimit::put_back(double own) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || own <= 0.0) {
        return;
    }
    spdlog::info("{} Putting the acceleration limit back to {:.0f}", kAccelLogTag, own);
    MachineLimits limits;
    limits.max_accel = own;
    api->advanced().set_machine_limits(
        limits, []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[ToolpathAccelLimit] Could not put the acceleration limit back: {}",
                         err.message);
        });
}

void ToolpathAccelLimit::on_print_state(PrintJobState job) {
    if (!loaded_) {
        return; // the state is not this printer's yet
    }
    if (printer_has_job(job)) {
        // The limit it holds from here on may be one that homing or the start macro set.
        following_ = following_ || names_toolpath_print();
        return;
    }
    if (!following_) {
        return;
    }
    following_ = false;
    if (job != PrintJobState::COMPLETE) {
        if (own_ > 0.0) {
            put_back(own_);
        } else {
            read_configured([this](double configured) { put_back(configured); },
                            [](const std::string&) {});
        }
        return;
    }
    // A file printed again ends with the limit of the day it was written.
    read(
        [this, own = own_](double, double live) {
            if (own > 0.0 && std::fabs(own - live) >= 1.0) {
                put_back(own);
            }
        },
        [](const std::string&) {});
}

// One print

ToolpathPrinter::ToolpathPrinter(PrinterState& state, Events events)
    : state_(state), events_(std::move(events)) {}

// The filament

void ToolpathPrinter::forget_filament_picks() {
    if (preparing_) {
        return; // the print being started still reads them
    }
    preset_.reset();
    lane_.reset();
    marks_lane_.reset();
}

void ToolpathPrinter::select_preset(int slot) {
    if (slot >= 0 && slot < presets::kPresetCount) {
        preset_ = slot;
    }
}

int ToolpathPrinter::preset() const {
    if (preset_) {
        return *preset_;
    }
    const auto loaded = get_active_material();
    return loaded ? presets::slot_for_material(loaded->material_name) : 0;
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
    return from ? from->material : presets::name(preset());
}

std::string ToolpathPrinter::catalog_id() const {
    if (const auto from = lane()) {
        return AmsState::instance().get_backend()->get_slot_info(from->slot_index).catalog_id;
    }
    const auto branded = MaterialSettingsManager::instance().get_preset_filament(preset());
    return branded ? branded->filament_id : std::string();
}

tuning::MachineSetup ToolpathPrinter::machine_setup() const {
    tuning::MachineSetup m;
    auto temps = presets::slot_temps(preset());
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
    const auto& tools = ToolState::instance();
    if (!tools.has_multiple_extruders()) {
        if (m.heater.empty()) {
            m.heater = "extruder";
        }
    } else if (const auto head = tools.head_number_for_nozzle(m.heater)) {
        select_test_print_head(m, *head);
    }
    add_test_print_commands(m, catalog_id());
    if (const auto from = lane()) {
        m.start_tool = from->current_tool_mapping;
    }
    return m;
}

void ToolpathPrinter::step_flow(int steps) {
    flow_ratio::step(material(), catalog_id(), steps);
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
        nozzle_size::nozzle_on_extruder(state_, extruder).value_or(nozzle_size::kDefaultNozzleMm));
}

ToolpathRefusal ToolpathPrinter::refusal(bool fits, bool has_toolpath, bool any_diameter) const {
    if (job_holds()) {
        return ToolpathRefusal::JobHoldsMachine;
    }
    const FilamentOpHeater* heater = get_filament_op_heater();
    if (!printer_reachable(state_) || (heater && heater->pending())) {
        return ToolpathRefusal::NotReady;
    }
    if (!lane() && preset() < 0) {
        return ToolpathRefusal::NoPreset;
    }
    if (!fits) {
        return ToolpathRefusal::DoesNotFit;
    }
    if (!has_toolpath) {
        return ToolpathRefusal::NoToolpath;
    }
    if (!any_diameter &&
        std::fabs(state_.get_discovery().filament_diameter_mm() - 1.75f) > kDiameterToleranceMm) {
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
    if (const auto reason = test_print_head_refusal(job.machine); !reason.empty()) {
        fail(reason);
        return;
    }
    job.bed = *area;
    job.fan_percent = tuning::fan_percent_for(job.machine.material);
    const int tool = std::max(job.machine.tool, 0);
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
            job.marks_flow_ratio = flow_ratio::ratio_for(
                marks->material, backend->get_slot_info(marks->slot_index).catalog_id);
        }
    } else {
        const int head = std::max(0, job.machine.tool);
        routing_[head] = head;
        job.max_flow_mm3_s = max_flow::limit_for(job.machine.material, catalog_id(), tool).mm3_s;
    }
    job.clear_skew = request.clear_skew;
    job.define_object = state_.get_discovery().has_exclude_object();

    const std::string dir = get_helix_cache_dir(
        request.generate ? std::string("test_print") : std::string(request.model->object));
    if (dir.empty()) {
        fail(lv_tr("No room to write the print file."));
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        fail(lv_tr("No connection to the printer."));
        return;
    }
    ToolpathAccelLimit* accel = get_toolpath_accel_limit();
    if (!accel) {
        fail(lv_tr("The printer is not ready."));
        return;
    }
    const auto tok = lifetime_.token();
    accel->read(
        [this, accel, tok, job, dir, gen](double own, double) {
            if (!tok.expired() && gen == gen_ && preparing_) {
                auto limited = job;
                limited.max_accel_mm_s2 = own;
                accel->remember(own);
                write(limited, dir);
            }
        },
        // The print sets its own acceleration, so without the printer's there would be none
        // to put back.
        [this, tok, gen](const std::string& reason) {
            if (!tok.expired() && gen == gen_ && preparing_) {
                fail(reason);
            }
        });
}

void ToolpathPrinter::write(const toolpath::PrintJob& job, const std::string& dir) {
    if (request_.generate) {
        write_generated(job, dir + "/" + request_.filename);
        return;
    }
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
        tok.defer("ToolpathPrinter::written", [this, ok, gen, out]() { written(ok, gen, out); });
    });
}

void ToolpathPrinter::write_generated(const toolpath::PrintJob& job, const std::string& out) {
    helix::http::HttpExecutor::slow().submit(
        [this, tok = lifetime_.token(), gen = gen_, job, generate = request_.generate, out]() {
            const std::string gcode = generate(job);
            std::ofstream file(out, std::ios::binary | std::ios::trunc);
            file << gcode;
            file.close();
            const bool none = gcode.empty();
            const bool ok = !none && file.good();
            tok.defer("ToolpathPrinter::generated", [this, ok, none, gen, out]() {
                written(ok, gen, out, none ? request_.no_file_text : std::string());
            });
        });
}

void ToolpathPrinter::written(bool ok, uint64_t gen, const std::string& local_path,
                              const std::string& reason) {
    if (gen != gen_ || !preparing_) {
        return;
    }
    if (ok) {
        upload(local_path);
    } else {
        std::remove(local_path.c_str());
        fail(reason.empty() ? std::string(lv_tr("Could not write the print file.")) : reason);
    }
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
        start_observer_ = watch_print_start(state_, this, [on_failed]() { on_failed({}); });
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

bool ToolpathPrinter::resume(const std::string& filename) {
    request_ = {};
    request_.filename = filename;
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
        options.extra_choices = {{extra_choice}};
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
